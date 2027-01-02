#include "evaluator.hxx"
#include "../common/stack_guard.hxx"
#include "../common/name_case.hxx"
#include "../ast/function_groups.hxx"
#include "../ast/type_splices.hxx"
#include "../semantic/analyzer.hxx"
#include "../common/utf8.hxx"
#include "../common/mangle.hxx"
#include "../compiled/expand.hxx"
#include "../common/prelude_loader.hxx"
#include "../common/digest.hxx"
#include "../common/integer_range.hxx"
#include "../common/file_io.hxx"
#include "../cache/cache.hxx"
#include "../common/runtime_dir.hxx"
#include "../hir/compile_time.hxx"
#include "../hir/persist.hxx"
#include "../common/timings.hxx"
#include "../common/type_def_utils.hxx"
#include "../semantic/declared_type.hxx"
#include "../common/signature_params.hxx"
#include "../common/named_arguments.hxx"
#include "../common/source_name.hxx"
#include "../lexer/lexer.hxx"
#include "../module/resolver.hxx"
#include "../module/parts.hxx"
#include "../module/shadowing.hxx"
#include "../parser/parser.hxx"
#include "../ast/type_text.hxx"
#include "../ast/walk.hxx"
#include "../common/well_known.hxx"
#include <algorithm>
#include <unordered_set>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <unordered_set>
#include <iostream>
#include <optional>
#include <set>

namespace kex::interpreter {

namespace {

// Holds a value in `slot` for one dispatch, and puts the earlier one back when
// it ends: the type a parameter declared `This` stands for (m_dispatchThisType).
struct ThisTypeScope {
    std::string& slot;
    std::string saved;
    ~ThisTypeScope() {
        slot = std::move(saved);
    }
};

// The names `body` assigns or rewrites with a `!` call, its nested blocks
// included: the `var`s a block shares with where it is written.
auto assignedNames(const std::vector<ast::ExprPtr>& body) -> std::unordered_set<std::string> {
    std::unordered_set<std::string> names;
    std::function<void(const ast::Expr&)> visit = [&](const ast::Expr& expr) {
        if (const auto* assignment = std::get_if<ast::AssignExpr>(&expr.kind)) {
            names.insert(assignment->name);
        } else if (const auto* call = std::get_if<ast::DotCall>(&expr.kind);
                   call && call->mutating && call->receiver) {
            if (const auto* receiver = std::get_if<ast::Identifier>(&call->receiver->kind)) {
                names.insert(receiver->name);
            }
        }
        ast::forEachChild(expr, [&](const ast::ExprPtr& child) { visit(*child); });
    };
    for (const auto& expr : body) {
        if (expr) {
            visit(*expr);
        }
    }

    return names;
}

// The atom literals `program` writes, into the atom table: on BEAM the atoms
// of loaded code exist before it runs, so `"ready".to(Atom)` finds `:ready`
// wherever it is written (kexhq/kex#797).
auto registerWrittenAtoms(const ast::Program& program) -> void {
    ast::forEachBodyExpr(program, [](const ast::Expr& body) {
        ast::anyExpr(body, [](const ast::Expr& expr) {
            if (const auto* atom = std::get_if<ast::AtomLiteral>(&expr.kind)) {
                registerAtom(atom->name);
            }
            return false;
        });
    });
}

} // namespace

} // namespace kex::interpreter

namespace kex::interpreter {

Evaluator::Evaluator() : Evaluator(&defaultPreludeInterfaces()) {}

Evaluator::Evaluator(IntrinsicsOnly) : m_interfaces(nullptr) {
    m_globalEnv = std::make_shared<Environment>();
    m_intrinsicEnv = std::make_shared<Environment>();
    m_env = m_globalEnv;
    m_scheduler = std::make_unique<Scheduler>(*this);
    registerBuiltins();
    m_equality.emplace(equalityHooks());
}

Evaluator::Evaluator(const semantic::ImportedInterfaces* interfaces) : m_interfaces(interfaces) {
    m_globalEnv = std::make_shared<Environment>();
    m_intrinsicEnv = std::make_shared<Environment>();
    m_env = m_globalEnv;
    for (auto& root : kex::standardLibraryModuleRoots()) {
        if (std::find(m_moduleRoots.begin(), m_moduleRoots.end(), root) == m_moduleRoots.end()) {
            m_moduleRoots.push_back(std::move(root));
        }
    }
    // Owns every process for this Evaluator's whole lifetime — there is
    // no "outside of a process" execution mode, matching BEAM, so this
    // always exists rather than being created lazily on first
    // spawn/receive use.
    m_scheduler = std::make_unique<Scheduler>(*this);
    registerBuiltins();
    m_equality.emplace(equalityHooks());
    // The Kex-written stdlib shadows the native builtins on every Evaluator, so
    // there is a single source of truth for stdlib behaviour regardless of entry
    // point (CLI, REPL, tests). No-op when no prelude source root is available.
    loadPrelude();
    // The prelude's type declarations (Optional, Result) re-register variant
    // constructors (Just, Ok, Error) via execTypeDef — but the generic
    // constructor loses typeParams/argParamIndex metadata that the native
    // factories (Value::just/ok/error) provide. Re-register the native
    // factories so they win and typeName() renders correctly
    // (e.g. "Result<String, ?>" not bare "Result").
    registerAdtConstructors();
}

auto Evaluator::defineIntrinsic(const std::string& name, NativeFunc fn) -> void {
    if (!kex::mangle::hasScope(name)) {
        throw std::logic_error("intrinsic identity must be category-qualified: " + name);
    }
    auto value = std::make_shared<Value>();
    value->data = FunctionValue{name, watchOutside(name, std::move(fn))};
    m_intrinsicEnv->define(name, std::move(value));
}

auto Evaluator::defineIntrinsic(const std::string& name, const ValuePtr& value) -> void {
    auto* function = value ? std::get_if<FunctionValue>(&value->data) : nullptr;
    if (!function || !function->native) {
        return;
    }
    defineIntrinsic(name, function->native);
}

namespace {
// Marks the evaluator as running compile-time code for as long as it lives,
// restoring what was there before (a validator may run inside a collapse).
struct CompileTimeScope {
    // The outermost scope owns the budget (CompileTimeBudget): a nested one
    // is the same evaluation, and spends from it.
    explicit CompileTimeScope(bool& flag)
        : m_flag(flag), m_saved(flag), m_savedBudget(t_compileTimeBudget) {
        m_flag = true;
        if (!t_compileTimeBudget) {
            t_compileTimeBudget = &m_budget;
        }
    }
    ~CompileTimeScope() {
        m_flag = m_saved;
        t_compileTimeBudget = m_savedBudget;
    }
    CompileTimeScope(const CompileTimeScope&) = delete;
    auto operator=(const CompileTimeScope&) -> CompileTimeScope& = delete;

private:
    bool& m_flag;
    bool m_saved;
    CompileTimeBudget* m_savedBudget;
    CompileTimeBudget m_budget;
};

// The name a module runs under: `module Leaf` inside `Mid` is `Mid.Leaf`,
// unless written so already.
auto moduleRunName(const ast::ModuleDef& mod, const std::string& parentModule) -> std::string {
    const bool alreadyQualified =
        !parentModule.empty() && mod.name.rfind(parentModule + ".", 0) == 0;
    return parentModule.empty() || alreadyQualified ? mod.name : parentModule + "." + mod.name;
}

template <typename Items>
auto collectModuleRunNames(
    const Items& items, const std::string& parent, std::unordered_set<std::string>& into) -> void {
    for (const auto& item : items) {
        if (const auto* mod = std::get_if<std::unique_ptr<ast::ModuleDef>>(&item); mod && *mod) {
            const auto name = moduleRunName(**mod, parent);
            into.insert(name);
            collectModuleRunNames((*mod)->body, name, into);
        }
    }
}

auto compileTimeEffectMessage(const std::string& call) -> std::string {
    return call + " reaches outside the program, and compile-time code must be pure";
}
} // namespace

CompileTimeEffect::CompileTimeEffect(std::string call)
    : ProgramError(compileTimeEffectMessage(call)), m_call(std::move(call)) {}

CompileTimeEffect::CompileTimeEffect(std::string call, SourceLocation where)
    : ProgramError(
          std::string(where.file) + ":" + std::to_string(where.line) + ":" +
          std::to_string(where.column) + ": " + compileTimeEffectMessage(call)),
      m_call(std::move(call)),
      m_where(where) {}

// By category, the part of the name before its last `.`: the built-ins of these only
// compute, and every other one may read or change something outside the
// program (a file, a socket, the clock, the environment, the terminal). Named
// the other way round, a category nobody listed was taken for pure: `File`,
// `Directory` and the TCP, TLS and UDP sockets were, so a collapse that read
// a file was kept and replayed after the file changed. Two of the pure
// categories have one that reads a file. A stream or feed only computes: one
// that draws from outside the program was made by a built-in that does not.
//
// Compile-time code may call only the pure ones (CompileTimeEffect), so a
// category missing here is a compile error there: list every one that only
// computes.
auto Evaluator::watchOutside(const std::string& name, NativeFunc fn) -> NativeFunc {
    static const std::unordered_set<std::string> pure{
        "AST",     "Atom",  "Binary", "Bits",   "Char",   "Digest", "Feed", "Float",     "Fun",
        "Integer", "Json",  "Kex",    "List",   "Map",    "Math",   "Mod",  "Namespace", "Number",
        "Option",  "Range", "Regex",  "Stream", "String", "Tuple",  "Type", "URI",       "URL",
    };
    // Built-ins without a category that only compute.
    static const std::unordered_set<std::string> pureUncategorized{
        "alpha?", "digit?", "inspect", "inspected", "letter?", "lower?", "space?", "upper?",
    };
    static const std::unordered_set<std::string> reads{"AST.parseFile", "Digest.fileSha256"};
    const auto category = kex::mangle::scopeOf(name);
    if (!fn || (category.empty() ? pureUncategorized.contains(name)
                                 : pure.contains(category) && !reads.contains(name))) {
        return fn;
    }
    return [this, name, category, fn = std::move(fn)](std::vector<ValuePtr> args) -> ValuePtr {
        if (m_compileTime) {
            throw CompileTimeEffect(sourceName(name));
        }
        if (m_sandbox && !m_sandbox->allows(category)) {
            throw SandboxViolation(
                SandboxViolation::Kind::NotAllowed, "Evaluator sandbox: " + sourceName(name) +
                                                        " is not allowed (add :" + category +
                                                        " to EvaluatorOptions.allow)");
        }
        return fn(std::move(args));
    };
}

auto Evaluator::setSandbox(SandboxLimits limits) -> void {
    m_sandbox = std::move(limits);
    m_sandboxSteps = 0;
    m_sandboxDepth = 0;
}

auto SandboxLimits::allows(const std::string& category) const -> bool {
    const auto lower = [](std::string_view text) {
        std::string result(text);
        for (auto& c : result) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        return result;
    };
    const auto wanted = lower(category);
    for (const auto& allowed : allow) {
        const auto name = lower(allowed);
        // `Net` covers `NetHTTP`: a prefix ending where the next word starts.
        if (wanted == name ||
            (wanted.starts_with(name) && category.size() > allowed.size() &&
             std::isupper(static_cast<unsigned char>(category[allowed.size()])))) {
            return true;
        }
    }
    return false;
}

auto Evaluator::defineModule(const std::string& name) -> void {
    m_globalEnv->define(name, Value::module(name));
}

auto Evaluator::definePublic(const std::string& name, NativeFunc fn) -> void {
    auto val = std::make_shared<Value>();
    val->data = FunctionValue{name, watchOutside(name, std::move(fn))};
    m_globalEnv->define(name, val);
}

auto Evaluator::defineDual(const std::string& name, NativeFunc fn) -> void {
    fn = watchOutside(name, std::move(fn));
    auto val = std::make_shared<Value>();
    val->data = FunctionValue{name, fn};
    m_globalEnv->define(name, val);
    defineIntrinsic(name, std::move(fn));
}

auto Evaluator::execute(const ast::Program& program) -> ValuePtr {
    registerWrittenAtoms(program);
    noteDeclaredModules(program);
    for (const auto& item : program.items) {
        execTopLevel(item);
    }
    resolvePendingUsings();
    resolvePendingExports();

    // The top-level program itself runs as one process (see
    // Scheduler::runToCompletion) — spawn/receive/Process.self at top level
    // go through the exact same path as inside a spawned process, with no
    // special-casing. Any processes spawned here that outlive this call
    // (e.g. a server loop that never explicitly terminates, matching
    // examples/proc_ping.kex) stay alive in the Scheduler's process table
    // for a later execute() call (e.g. the next REPL line) to `send` to.
    ValuePtr lastResult = m_scheduler->runToCompletion(
        [this, &program]() -> ValuePtr {
            // The top-level bindings first (`let later = 5`, wrapped in synthetic
            // main blocks): a binding is a declaration, there for `main` wherever
            // it is written, as it is on BEAM and to the checker.
            ValuePtr result = Value::none();
            for (const bool bindings : {true, false}) {
                for (const auto& item : program.items) {
                    if (auto* main = std::get_if<std::unique_ptr<ast::MainBlock>>(&item);
                        main && (*main)->synthetic == bindings) {
                        result = execMainBlock(**main);
                    }
                }
            }
            return result;
        },
        m_globalEnv);

    // describe/it/assert summary — only printed if any `it` ran, so
    // programs that don't use the testing DSL see no extra output.
    if (m_testReportMode == TestReportMode::Json) {
        reportTestSummary();
    } else if (
        m_testsPassed + m_testsFailed + m_testsSkipped > 0 &&
        m_testReportMode == TestReportMode::Pretty) {
        std::string summary =
            "\n" + std::to_string(m_testsPassed) + " passed, " + std::to_string(m_testsFailed) +
            " failed" +
            (m_testsSkipped > 0 ? ", " + std::to_string(m_testsSkipped) + " skipped"
                                : std::string()) +
            "\n";
        m_output += summary;
        std::cout << summary;
    }

    return lastResult;
}

auto Evaluator::evaluateFunction(
    const ast::Program& program,
    const std::string& name,
    std::vector<ValuePtr> args,
    std::chrono::milliseconds timeout) -> ValuePtr {
    const CompileTimeScope compileTime{m_compileTime};
    m_deadline = std::chrono::steady_clock::now() + timeout;
    try {
        noteDeclaredModules(program);
        for (const auto& item : program.items) {
            checkDeadline();
            execTopLevel(item);
        }
        resolvePendingUsings();
        resolvePendingExports();
        return evaluateLoadedFunction(name, std::move(args), timeout);
    } catch (...) {
        m_deadline.reset();
        throw;
    }
}

auto Evaluator::evaluateLoadedFunction(
    const std::string& name, std::vector<ValuePtr> args, std::chrono::milliseconds timeout)
    -> ValuePtr {
    const CompileTimeScope compileTime{m_compileTime};
    m_deadline = std::chrono::steady_clock::now() + timeout;
    try {
        // Process termination is meaningful at runtime but must become an
        // ordinary validator crash during compilation, never terminate the
        // compiler process.
        auto blockedTermination = [](std::vector<ValuePtr>) -> ValuePtr {
            throw ProcessExit("process termination is not allowed during compile-time evaluation");
        };
        definePublic("die", blockedTermination);
        defineIntrinsic("System.die", blockedTermination);
        defineIntrinsic("System.exit", blockedTermination);

        auto result = m_scheduler->runToCompletion(
            [this, &name, &args]() mutable -> ValuePtr {
                return callFunction(name, std::move(args), {}, SourceLocation{});
            },
            m_globalEnv);
        m_deadline.reset();
        return result;
    } catch (...) {
        m_deadline.reset();
        throw;
    }
}

// Shared body of the compile-time sandbox: arm the deadline, block process
// termination, load `program`'s declarations, then run `produce` on the
// scheduler — for the same reason evaluateFunction's call does, since
// compile-time code may touch anything the runtime offers and the fiber
// machinery has to be live.
auto Evaluator::runCompileTime(
    const ast::Program* program,
    std::chrono::milliseconds timeout,
    const std::function<void()>& produce) -> void {
    const CompileTimeScope compileTime{m_compileTime};
    m_deadline = std::chrono::steady_clock::now() + timeout;
    try {
        auto blockedTermination = [](std::vector<ValuePtr>) -> ValuePtr {
            throw ProcessExit("process termination is not allowed during compile-time evaluation");
        };
        definePublic("die", blockedTermination);
        defineIntrinsic("System.die", blockedTermination);
        defineIntrinsic("System.exit", blockedTermination);

        m_scheduler->runToCompletion(
            [this, program, &produce]() -> ValuePtr {
                if (program) {
                    noteDeclaredModules(*program);
                    for (const auto& item : program->items) {
                        checkDeadline();
                        execTopLevel(item);
                    }
                    resolvePendingUsings();
                    resolvePendingExports();
                }
                produce();
                return Value::unit();
            },
            m_globalEnv);
        m_deadline.reset();
    } catch (...) {
        m_deadline.reset();
        throw;
    }
}

auto Evaluator::recordFieldOrder() const
    -> std::unordered_map<std::string, std::vector<std::string>> {
    std::unordered_map<std::string, std::vector<std::string>> order;
    for (const auto& [name, def] : m_recordDefs) {
        if (!def) {
            continue;
        }
        auto& fields = order[name];
        fields.reserve(def->fields.size());
        for (const auto& field : def->fields) {
            fields.push_back(field.name);
        }
    }
    return order;
}

auto Evaluator::evaluateConstants(
    const ast::Program& program,
    const std::vector<std::string>& names,
    std::chrono::milliseconds timeout) -> std::vector<ValuePtr> {
    std::vector<ValuePtr> values;
    runCompileTime(&program, timeout, [&] {
        values.reserve(names.size());
        for (const auto& name : names) {
            checkDeadline();
            values.push_back(callFunction(name, {}, {}, SourceLocation{}));
        }
    });
    return values;
}

auto Evaluator::evaluateExpressions(
    const ast::Program& program,
    const std::vector<ExpressionRequest>& requests,
    std::chrono::milliseconds timeout,
    std::vector<std::string>* reasons) -> std::vector<ValuePtr> {
    return evaluateRequests(&program, requests, timeout, reasons);
}

auto Evaluator::evaluateMoreExpressions(
    const std::vector<ExpressionRequest>& requests,
    std::chrono::milliseconds timeout,
    std::vector<std::string>* reasons) -> std::vector<ValuePtr> {
    return evaluateRequests(nullptr, requests, timeout, reasons);
}

auto Evaluator::evaluateRequests(
    const ast::Program* program,
    const std::vector<ExpressionRequest>& requests,
    std::chrono::milliseconds timeout,
    std::vector<std::string>* reasons) -> std::vector<ValuePtr> {
    std::vector<ValuePtr> values;
    auto note = [&](std::string why) {
        if (reasons) {
            reasons->push_back(std::move(why));
        }
    };
    runCompileTime(program, timeout, [&] {
        values.reserve(requests.size());
        for (const auto& request : requests) {
            checkDeadline();
            if (!request.expr) {
                values.push_back(nullptr);
                note("there is no expression to evaluate");
                continue;
            }
            // Each request gets its own scope, so one expression's
            // placeholders are invisible to the next and a name that is also a
            // real global is shadowed only while this expression runs.
            pushEnv();
            try {
                for (std::size_t i = 0; i < request.placeholders.size(); i++) {
                    auto placeholder = std::make_shared<Value>();
                    placeholder->data = PlaceholderValue{i, request.placeholders[i]};
                    m_env->define(request.placeholders[i], std::move(placeholder));
                }
                values.push_back(eval(*request.expr));
                note("");
            } catch (const EvaluationTimeout&) {
                popEnv();
                throw;
            } catch (const std::exception& why) {
                // Not compile-time evaluable after all — a PlaceholderMisuse
                // (the builder needed a value only the running program has) or
                // anything else. Either way the caller keeps the runtime form,
                // which is always correct.
                values.push_back(nullptr);
                note(why.what());
            }
            popEnv();
        }
    });
    return values;
}

auto Evaluator::checkDeadline() const -> void {
    if (m_deadline && std::chrono::steady_clock::now() >= *m_deadline) {
        throw EvaluationTimeout{};
    }
}

auto Evaluator::noteDeclaredModules(const ast::Program& program) -> void {
    collectModuleRunNames(program.items, "", m_declaredModules);
}

auto Evaluator::resolvePendingUsings() -> void {
    for (const auto& [owner, block] : std::exchange(m_pendingUsings, {})) {
        execUsingBlock(*block, owner);
    }
}

auto Evaluator::resolvePendingExports() -> void {
    while (!m_pendingExports.empty()) {
        auto pendingExports = std::move(m_pendingExports);
        m_pendingExports.clear();
        for (const auto& pending : pendingExports) {
            std::string targetName = pending.decl->module.dotted();
            if (targetName == pending.owner) {
                throw RuntimeError("module cannot export itself", pending.decl->location);
            }

            auto target = m_moduleRegistry.find(targetName);
            if (target == m_moduleRegistry.end()) {
                targetName = ensureModuleLoaded(targetName, pending.decl->location, pending.owner);
                target = m_moduleRegistry.find(targetName);
            }
            if (target == m_moduleRegistry.end()) {
                throw RuntimeError(
                    "unknown module exported by " + pending.owner + ": " + targetName,
                    pending.decl->location);
            }

            const auto alias = pending.decl->alias.value_or(pending.decl->module.parts.back());
            const auto viewName = pending.owner + "." + alias;
            ModuleEntry view;
            for (const auto& [name, value] : target->second.exports) {
                if (!pending.decl->onlyNames.empty() &&
                    std::find(
                        pending.decl->onlyNames.begin(), pending.decl->onlyNames.end(), name) ==
                        pending.decl->onlyNames.end()) {
                    continue;
                }
                if (std::find(
                        pending.decl->exceptNames.begin(), pending.decl->exceptNames.end(), name) !=
                    pending.decl->exceptNames.end()) {
                    continue;
                }
                view.exports.emplace(name, value);
                m_env->define(kex::mangle::qualify(viewName, name), value);
            }
            if (view.exports.empty()) {
                throw RuntimeError(
                    "module export exposes no public names from " + targetName,
                    pending.decl->location);
            }

            auto& owner = m_moduleRegistry[pending.owner];
            owner.submodules[alias] = viewName;
            m_moduleRegistry[viewName] = std::move(view);
            m_env->define(kex::mangle::qualify(pending.owner, alias), Value::module(viewName));
        }
    }
}

auto Evaluator::ensureModuleLoaded(
    const std::string& moduleName, SourceLocation loc, const std::string& currentModule)
    -> std::string {
    const auto loaded = [this](const std::string& name) {
        const auto it = m_moduleRegistry.find(name);
        return it != m_moduleRegistry.end() && !it->second.parentOnly;
    };
    if (loaded(moduleName)) {
        return moduleName;
    }

    module::Resolver resolver(m_moduleRoots);
    auto resolved = resolver.resolve(moduleName, currentModule);
    if (!resolved) {
        // A parent with no file of its own is a namespace, nothing to load.
        if (m_moduleRegistry.contains(moduleName)) {
            return moduleName;
        }
        if (module::Resolver::isForeignNamespace(moduleName)) {
            throw RuntimeError("foreign module interop is not implemented: " + moduleName, loc);
        }
        // `using Leaf` written inside `module Mid` reaches here already
        // qualified as `Mid.Leaf`, because a nested module is the first
        // reading. When no such nested module exists, the name meant the
        // top-level `Leaf` all along — try it before giving up, or a module
        // can never import a sibling module.
        if (const auto dot = moduleName.rfind('.'); dot != std::string::npos) {
            const auto bare = moduleName.substr(dot + 1);
            if (auto sibling = resolver.resolve(bare, "")) {
                m_loadingModules.erase(moduleName);
                return ensureModuleLoaded(sibling->moduleName, loc, "");
            }
        }
        throw RuntimeError("unknown module: " + moduleName, loc);
    }
    const auto canonicalName = resolved->moduleName;
    // Found through the file of a module enclosing it (`Culture.Culture` in
    // culture.kex, `module Culture`), not by its own path.
    const bool throughEnclosing = resolved->enclosing;
    if (loaded(canonicalName)) {
        return canonicalName;
    }
    // A part of a module split over a directory (`Time.Clock` in
    // time/clock.kex, headed `module Time`) loads with that module, as
    // `using Time` would: on its own, its calls into the rest of `Time` find
    // nothing. So does a module nested in such a part, found through it
    // (`Net.Socket.TCP.Endpoint` in net/socket/tcp.kex, headed `module
    // Net.Socket`): its functions call the `private do` helpers of the other
    // files of `Net.Socket`.
    {
        const auto owner = module::partOwner(canonicalName, resolved->path);
        if (!owner.empty() && !m_loadingModules.contains(owner) && !loaded(owner)) {
            ensureModuleLoaded(owner, loc, "");
            if (loaded(canonicalName)) {
                return canonicalName;
            }
        }
    }
    if (!m_loadingModules.insert(canonicalName).second) {
        // Already being loaded. For a genuine cycle the name is right and the
        // half-built module is what the caller gets. But a RELATIVE candidate
        // reaching here means the container heuristic sent us back into the
        // file we are already executing — `using Leaf` inside `module Mid`
        // resolving `Mid.Leaf` to `mid.kex` — and returning that name hands
        // the caller a module nothing will ever define. The absolute name is
        // what was meant.
        if (canonicalName != moduleName) {
            if (auto sibling = module::Resolver(m_moduleRoots).resolve(moduleName, "")) {
                return ensureModuleLoaded(sibling->moduleName, loc, "");
            }
        }
        return canonicalName;
    }

    // A module file is parsed and expanded once per process, for every
    // evaluator that loads it: each compile-time sandbox is a fresh
    // evaluator, and a module with a `compiled do` of its own runs sandboxes
    // to expand, which load the modules it uses, which expand theirs. Done
    // again in every sandbox, that multiplied with each level (a repository
    // over a schema over Harmat). The file's size and modification time are
    // part of the key, so an edited file — in the REPL — is read again.
    struct ExpandedModule {
        std::shared_ptr<std::string> path;
        std::shared_ptr<ast::Program> program;
        // The files its expansion read (compiled::DependencyRecorder),
        // repeated to whoever loads it from here instead.
        std::set<std::string> dependencies;
        // The module checked, once per process: the walker
        // reads its answers as it reads the entry program's.
        std::shared_ptr<hir::CheckedProgram> checked;
    };
    static std::unordered_map<std::string, ExpandedModule> expandedModules;
    // Parses, expands, checks and runs one source file of the module: its own,
    // then each part of a module split over a directory (moduleParts).
    const auto loadSource = [&](std::string sourcePath) -> void {
        std::string cacheKey;
        {
            std::error_code ec;
            const auto size = std::filesystem::file_size(sourcePath, ec);
            const auto modified =
                std::filesystem::last_write_time(sourcePath, ec).time_since_epoch().count();
            cacheKey = sourcePath + "|" + canonicalName + "|" +
                       std::to_string(static_cast<unsigned long long>(size)) + "|" +
                       std::to_string(static_cast<long long>(modified));
            for (const auto& root : m_moduleRoots) {
                cacheKey += "|" + root;
            }
        }
        compiled::noteDependency(sourcePath);
        std::shared_ptr<std::string> path;
        std::shared_ptr<ast::Program> program;
        if (const auto cached = expandedModules.find(cacheKey); cached != expandedModules.end()) {
            path = cached->second.path;
            program = cached->second.program;
            compiled::noteDependencies(cached->second.dependencies);
        } else {
            std::optional<compiled::DependencyRecorder> recorder;
            if (compiled::recordingDependencies()) {
                recorder.emplace();
                compiled::noteDependency(sourcePath);
            }
            path = std::make_shared<std::string>(std::move(sourcePath));
            std::ifstream input(*path);
            std::string source(
                (std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
            Lexer lexer(std::move(source), *path);
            Parser parser(lexer.tokenizeAll(), *path);
            program = std::make_shared<ast::Program>(parser.parseProgram());
            if (!parser.diagnostics().empty()) {
                const auto& diagnostic = parser.diagnostics().front();
                m_loadingModules.erase(canonicalName);
                throw RuntimeError(
                    "failed to parse module " + canonicalName + ": " + diagnostic.message,
                    diagnostic.location);
            }
            // A source root can supply a leading package namespace for leaf module
            // declarations. Qualify such a declaration with the resolver's canonical
            // identity before executing it, just as the compiled module loader does.
            for (auto& item : program->items) {
                auto* module = std::get_if<std::unique_ptr<ast::ModuleDef>>(&item);
                if (!module || !*module || (*module)->name.find('.') != std::string::npos ||
                    throughEnclosing) {
                    continue;
                }
                const auto dot = canonicalName.rfind('.');
                if (dot != std::string::npos && canonicalName.substr(dot + 1) == (*module)->name) {
                    (*module)->name = canonicalName;
                    break;
                }
            }
            // A module asked for while it is itself being expanded — its own
            // `compiled do` runs in a sandbox that loads it — is run as it was
            // written: the tree-walker runs a `compiled do` as ordinary code, and
            // expanding it again from in here would never finish.
            static std::unordered_set<std::string> expanding;
            // Expansion marks a module that shadows a stdlib one; one run as
            // written still needs that (module/shadowing.hxx).
            module::shadowStandardLibraryModules(*program, *path, m_moduleRoots);
            if (expanding.insert(cacheKey).second) {
                std::vector<semantic::Diagnostic> expandDiagnostics;
                compiled::ExpandOptions expandOptions;
                expandOptions.sourcePath = *path;
                expandOptions.moduleRoots = m_moduleRoots;
                expandOptions.interfaces = m_interfaces;
                bool expanded;
                try {
                    expanded = compiled::expand(*program, expandDiagnostics, expandOptions);
                } catch (...) {
                    expanding.erase(cacheKey);
                    m_loadingModules.erase(canonicalName);
                    throw;
                }
                expanding.erase(cacheKey);
                if (!expanded) {
                    const auto& diagnostic = expandDiagnostics.front();
                    m_loadingModules.erase(canonicalName);
                    throw RuntimeError(
                        "failed to expand module " + canonicalName + ": " + diagnostic.message,
                        diagnostic.location);
                }
                expandedModules.emplace(
                    cacheKey,
                    ExpandedModule{
                        path, program, recorder ? recorder->files() : std::set<std::string>{}});
            }
        }

        // Checked as its own unit against the prelude's interfaces, so a module
        // loaded at run time is evaluated on the checker's answers too, once per
        // process.
        if (m_interfaces) {
            std::shared_ptr<hir::CheckedProgram> checked;
            if (const auto cached = expandedModules.find(cacheKey);
                cached != expandedModules.end() && cached->second.program == program) {
                if (!cached->second.checked) {
                    cached->second.checked = hir::checkSilently(*program, m_interfaces);
                }
                checked = cached->second.checked;
            } else {
                checked = hir::checkSilently(*program, m_interfaces);
            }
            m_programs.push(&*checked->program);
            m_checkedPrograms.push_back(std::move(checked));
        }
        m_loadedModulePaths.push_back(path);
        auto* ownedProgram = program.get();
        m_loadedModulePrograms.push_back(program);
        // A module's declarations are global for the rest of the run. Loading is
        // lazy, so this can fire from inside a function body — executing the
        // items against the CURRENT m_env would define them into that call's
        // transient scope, and every binding would vanish when the call returned:
        // the first `FS.File.read` through a wrapper function registered
        // `FS.File::read` in the wrapper's local env and the next call reported
        // `Undefined function: FS.File.read` (issue #144's secondary bug). Swap
        // to the global environment for the duration of the load.
        {
            auto savedEnv = m_env;
            m_env = m_globalEnv;
            try {
                noteDeclaredModules(*ownedProgram);
                for (const auto& item : ownedProgram->items) {
                    execTopLevel(item);
                }
                resolvePendingUsings();
            } catch (...) {
                m_env = std::move(savedEnv);
                throw;
            }
            m_env = std::move(savedEnv);
        }
    };
    const auto modulePath = resolved->path;
    loadSource(resolved->path);
    if (!throughEnclosing) {
        for (const auto& part : module::moduleParts(canonicalName, modulePath)) {
            loadSource(part);
        }
    }
    m_loadingModules.erase(canonicalName);

    if (!m_moduleRegistry.contains(canonicalName)) {
        // The relative candidate matched a FILE without that file defining the
        // nested module: `using Leaf` inside `module Mid` tries `Mid.Leaf`
        // first, and `mid.kex` answers it, because that is how a container
        // module (`module Shop do module Cart`) is found. When the nested
        // module turns out not to exist, the absolute name is still owed a
        // look — `Leaf` means the top-level `Leaf`.
        //
        // Mirrors the same fallback in lsp::Workspace::ensureModule. Without it a
        // module that imports another module fails at run time having already
        // type-checked.
        if (canonicalName != moduleName) {
            if (auto plain = module::Resolver(m_moduleRoots).resolve(moduleName, "")) {
                m_loadingModules.erase(canonicalName);
                return ensureModuleLoaded(plain->moduleName, loc, "");
            }
        }
        throw RuntimeError("resolved file does not define module " + canonicalName, loc);
    }
    return canonicalName;
}

// See TypeChecker::resolveModulePath (kexhq/kex#229) for the precedence this
// mirrors: an active `using M` aliases bare `name` when it is `M`'s last
// segment or an immediate child `M.name`; failing that, a globally unique
// loaded module ending in `.name` is a last resort — which is what lets
// `UnorderedSet.from(…)` work from the same `using Data.Set` that only
// aliases `Set` under the first rule, since `Data.Set` and `Data.UnorderedSet`
// share a file but not a parent/child relationship.
auto Evaluator::resolveNamespaceAlias(const std::string& name, SourceLocation loc)
    -> std::optional<std::string> {
    if (m_moduleRegistry.contains(name)) {
        return name;
    }
    auto lastSegmentOf = [](const std::string& module) {
        const auto dot = module.rfind('.');
        return dot == std::string::npos ? module : module.substr(dot + 1);
    };
    std::vector<std::string> candidates;
    for (const auto& scope : m_usingModules) {
        for (const auto& imported : scope) {
            if (lastSegmentOf(imported) == name) {
                candidates.push_back(imported);
            }
            if (auto it = m_moduleRegistry.find(imported); it != m_moduleRegistry.end()) {
                if (auto sub = it->second.submodules.find(name);
                    sub != it->second.submodules.end()) {
                    candidates.push_back(sub->second);
                }
            }
        }
    }
    std::sort(candidates.begin(), candidates.end());
    candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());
    if (candidates.size() == 1) {
        try {
            return ensureModuleLoaded(candidates.front(), loc, m_currentModule);
        } catch (const RuntimeError&) {
            return std::nullopt;
        }
    }
    if (!candidates.empty()) {
        return std::nullopt;
    }

    std::optional<std::string> unique;
    const auto suffix = "." + name;
    for (const auto& [candidate, _] : m_moduleRegistry) {
        if (candidate.size() <= suffix.size() ||
            candidate.compare(candidate.size() - suffix.size(), suffix.size(), suffix) != 0) {
            continue;
        }
        if (unique && *unique != candidate) {
            return std::nullopt;
        }
        unique = candidate;
    }
    return unique;
}

auto Evaluator::usingModuleNamed(const std::string& name, const ast::Expr& call)
    -> std::optional<std::string> {
    auto lastSegmentOf = [](const std::string& module) {
        const auto dot = module.rfind('.');
        return dot == std::string::npos ? module : module.substr(dot + 1);
    };
    std::vector<std::string> candidates;
    for (const auto& scope : m_usingModules) {
        for (const auto& imported : scope) {
            if (lastSegmentOf(imported) == name) {
                candidates.push_back(imported);
            }
            if (auto it = m_moduleRegistry.find(imported); it != m_moduleRegistry.end()) {
                if (auto sub = it->second.submodules.find(name);
                    sub != it->second.submodules.end()) {
                    candidates.push_back(sub->second);
                }
            }
        }
    }
    std::sort(candidates.begin(), candidates.end());
    candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());
    if (candidates.empty()) {
        return std::nullopt;
    }
    // Of several (`Net.DNS` and its `Net.DNS.DNS` after `using Net.DNS`),
    // the one whose function the checker selected.
    if (const auto* selected =
            m_programs.empty() ? nullptr : m_programs.selectedSignatureOf(call)) {
        const auto module = kex::mangle::scopeOf(selected->name);
        if (std::find(candidates.begin(), candidates.end(), module) != candidates.end()) {
            return module;
        }
    }
    if (candidates.size() == 1) {
        return candidates.front();
    }
    return std::nullopt;
}

auto Evaluator::defineImported(
    const std::string& bindingName,
    const std::string& logicalName,
    const std::string& sourceModule,
    bool explicitImport,
    const std::string& moduleScope,
    ValuePtr value,
    SourceLocation loc) -> void {
    ImportOrigin* existing = nullptr;
    if (!moduleScope.empty()) {
        const auto key = kex::mangle::qualify(moduleScope, logicalName);
        if (auto it = m_moduleImportOrigins.find(key); it != m_moduleImportOrigins.end()) {
            existing = &it->second;
        }
        if (!existing) {
            m_moduleImportOrigins[key] = {sourceModule, explicitImport};
        }
    } else {
        for (auto it = m_importScopes.rbegin(); it != m_importScopes.rend(); ++it) {
            if (auto found = it->find(logicalName); found != it->end()) {
                existing = &found->second;
                break;
            }
        }
        if (!existing) {
            m_importScopes.back()[logicalName] = {sourceModule, explicitImport};
        }
    }

    if (existing && existing->module != sourceModule) {
        // A module and a value do not collide: a module is named only as a
        // call's receiver or a path's head, a value everywhere else, as the
        // checker keeps them. `using Net` brings the NetOperation constructor
        // `TCP`, `using Net.Socket` the module `TCP`. The value keeps the
        // binding; the receiver `TCP` still finds the module through the
        // `using` (resolveNamespaceAlias).
        const auto standing = m_env->get(bindingName);
        const bool newIsModule = value && std::holds_alternative<ModuleValue>(value->data);
        const bool standingIsModule =
            standing && std::holds_alternative<ModuleValue>(standing->data);
        if (standing && newIsModule != standingIsModule) {
            if (newIsModule) {
                return;
            }
            *existing = {sourceModule, explicitImport};
            m_env->define(bindingName, std::move(value));
            return;
        }
        // Nor do a type and a constructor, as the checker keeps them
        // (kexhq/kex#1650): the constructor is what the name is as a value.
        const auto isType = [&](const std::string& module, const ValuePtr& named) {
            const auto declared = m_moduleDeclaredTypes.find(module);
            return named && std::holds_alternative<RecordValue>(named->data) &&
                   declared != m_moduleDeclaredTypes.end() &&
                   declared->second.contains(logicalName);
        };
        const bool newIsType = isType(sourceModule, value);
        if (standing && newIsType != isType(existing->module, standing)) {
            if (!newIsType) {
                *existing = {sourceModule, explicitImport};
                m_env->define(bindingName, std::move(value));
            }
            return;
        }
        if (explicitImport && !existing->explicitImport) {
            *existing = {sourceModule, true};
        } else if (!explicitImport && existing->explicitImport) {
            return;
        } else {
            throw RuntimeError(
                "ambiguous name `" + logicalName + "`, imported from both `" + existing->module +
                    "` and `" + sourceModule + "`",
                loc);
        }
    }
    // A receiver-typed import does not SHADOW an existing binding of the same
    // name — it joins the type-directed dispatch instead. `using Units.SI`
    // otherwise rebound the plain `to` to a function whose first parameter is
    // annotated `Measure`, and since a bare-name call cannot consult that
    // annotation, every conversion in the program went there and answered
    // None. The import stays reachable: resolveFunctionName finds it through
    // m_importScopes when the receiver actually matches.
    if (m_env->get(bindingName)) {
        auto defs = m_functionDefs.find(kex::mangle::qualify(sourceModule, logicalName));
        if (defs != m_functionDefs.end()) {
            for (const auto* def : defs->second) {
                for (const auto& clause : def->clauses) {
                    if (clause.params.empty()) {
                        continue;
                    }
                    const auto& first = clause.params.front();
                    if (first.type && *first.type &&
                        std::holds_alternative<ast::TypeName>((*first.type)->kind)) {
                        return;
                    }
                }
            }
        }
    }
    m_env->define(bindingName, std::move(value));
}

namespace {

// The values a sized integer type holds, `Int8` -128..127, or nothing for a
// name that is no sized integer.
auto sizedIntegerRange(const std::string& name) -> std::optional<std::pair<mpz_class, mpz_class>> {
    const auto type = semantic::builtinType(name);
    const auto* sized = type ? std::get_if<semantic::SizedIntType>(&type->kind) : nullptr;
    return sized ? std::optional{integerRange(sized->bits, sized->isSigned)} : std::nullopt;
}

// The walker's prelude, and what one check of the whole stdlib decided about
// it. The program is the prelude's declarations in manifest order, as the
// walker runs them. The check reads them as BEAM's build does: the prelude,
// then every opt-in module under the stdlib root, nested ones included. The
// prelude's are lent into a program of its own for it and given back, so its
// HIR answers for the nodes the walker runs. A check that finds an error
// answers nothing.
struct CheckedPrelude {
    const ast::Program* program = nullptr;
    const hir::Program* checked = nullptr;
};

auto heldLocation(const ast::TopLevelItem& item) -> std::string_view {
    return std::visit(
        [](const auto& node) -> std::string_view {
            return node ? node->location.file : std::string_view{};
        },
        item);
}

auto checkPrelude(ast::Program& prelude, const std::vector<std::string>& files)
    -> const hir::Program* {
    // Manifest order is the compilation order: the tiers one after another.
    const auto& ordered = files;
    const auto root = kex::standardLibraryRoot();
    if (ordered.empty() || !root) {
        return nullptr;
    }
    // Kept for the process: the HIR points into it.
    auto* checking = new ast::Program();
    std::vector<std::pair<std::size_t, std::size_t>> lent; // prelude slot, checking slot
    for (const auto& file : ordered) {
        for (std::size_t i = 0; i < prelude.items.size(); ++i) {
            if (heldLocation(prelude.items[i]) == file) {
                lent.emplace_back(i, checking->items.size());
                checking->items.push_back(std::move(prelude.items[i]));
            }
        }
    }
    for (const auto& file : kex::optInStdlibSources(*root)) {
        std::ifstream in(file);
        std::string src((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        Lexer lex(std::move(src), file);
        Parser parser(lex.tokenizeAll(), file);
        auto parsed = parser.parseProgram();
        for (auto& item : parsed.items) {
            if (ast::isMergedDeclaration(item)) {
                checking->items.push_back(std::move(item));
            }
        }
    }
    const auto started = std::chrono::steady_clock::now();
    auto* analysis = new semantic::Analyzer();
    const bool clean = analysis->analyze(*checking);
    if (kex::timings::enabled()) {
        std::fprintf(
            stderr, "    prelude check (walker)  %.1f ms, %s\n",
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started)
                .count(),
            clean ? "clean" : "errors: running on the values");
    }
    const hir::Program* checked = clean ? new hir::Program(*checking, *analysis) : nullptr;
    for (const auto& [slot, at] : lent) {
        prelude.items[slot] = std::move(checking->items[at]);
    }
    return checked;
}

// The prelude's checked program from the cache, when this toolchain saved
// one; otherwise checked here, and saved for the next process.
auto cachedPreludeCheck(ast::Program& prelude, const std::vector<std::string>& files)
    -> const hir::Program* {
    const auto order = hir::nodeOrder(prelude);
    std::optional<std::filesystem::path> path;
    if (const auto dir = kex::cache::directory("walker-prelude")) {
        path =
            *dir / (kex::sha256Hex("kex-walker-prelude-v1\n" + kex::cache::toolchainFingerprint()) +
                    ".bin");
    }
    if (path) {
        if (const auto bytes = readFileBytes(*path)) {
            if (auto loaded = hir::load(prelude, order, *bytes)) {
                return loaded.release();
            }
        }
    }
    const auto* checked = checkPrelude(prelude, files);
    if (checked && path) {
        const auto bytes = hir::save(*checked, prelude, order);
        kex::cache::atomicWrite(
            *path, std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
    }
    return checked;
}

} // namespace

auto Evaluator::loadPrelude() -> void {
    if (m_preludeLoaded) {
        return;
    }
    // Parse the prelude once and cache the merged declarations. The AST must
    // outlive every Evaluator (m_functionDefs keeps raw pointers into it), so
    // it is a function-local static — shared across all instances.
    static const CheckedPrelude prelude = []() -> CheckedPrelude {
        auto* prog = new ast::Program();
        auto files = kex::preludeSourceFiles();
        if (files.empty()) {
            return {prog, nullptr}; // no prelude available — run without
        }
        for (const auto& f : files) {
            std::ifstream in(f);
            std::string src((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            Lexer lex(std::move(src), f);
            Parser parser(lex.tokenizeAll(), f);
            auto parsed = parser.parseProgram();
            for (auto& item : parsed.items) {
                if (ast::isMergedDeclaration(item)) {
                    prog->items.push_back(std::move(item));
                }
            }
        }
        return {prog, cachedPreludeCheck(*prog, files)};
    }();
    registerWrittenAtoms(*prelude.program);
    // Read after the program's own: prelude functions run on what the
    // checker decided about them, as BEAM's prelude is lowered with it.
    m_programs.setBase(prelude.checked);
    // Traits, and the make blocks that give them their defaults, run first: a
    // make block that implements a trait copies the trait's defaults as it
    // runs (execMakeDef), so `make Enumerable` has to be in place before
    // `make String, implement: Enumerable`. The manifest orders the prelude
    // for compiling; this order used to come from it only by chance, and
    // `"hello".count { ... }` reached String's `count` once it changed.
    std::unordered_set<std::string> traits;
    for (const auto& item : prelude.program->items) {
        if (const auto* trait = std::get_if<std::unique_ptr<ast::TraitDef>>(&item);
            trait && *trait) {
            traits.insert((*trait)->name);
        }
    }
    const auto first = [&](const ast::TopLevelItem& item) {
        if (std::holds_alternative<std::unique_ptr<ast::TraitDef>>(item)) {
            return true;
        }
        const auto* make = std::get_if<std::unique_ptr<ast::MakeDef>>(&item);
        if (!make || !*make || !(*make)->target) {
            return false;
        }
        const auto* named = std::get_if<ast::TypeName>(&(*make)->target->kind);
        return named && !named->parts.empty() && traits.contains(named->parts.back());
    };
    for (const auto& item : prelude.program->items) {
        if (first(item)) {
            execTopLevel(item);
        }
    }
    for (const auto& item : prelude.program->items) {
        if (!first(item)) {
            execTopLevel(item);
        }
    }
    m_preludeLoaded = true;
}

auto Evaluator::setReplMode(bool enabled) -> void {
    m_replMode = enabled;
}

auto Evaluator::setMocksAllowed(bool allowed) -> void {
    m_mocksAllowed = allowed;
}

// Wording is shared with the BEAM gate (kex_test:require_mocks_allowed/1 in
// runtime/src/kex_test.erl): both backends must deny with the same line, or
// the -R parity suites diff them apart.
auto Evaluator::requireMocksAllowed(const std::string& api) const -> void {
    if (m_mocksAllowed) {
        return;
    }
    throw ProgramError(
        api + " is test-only — Mock.* runs in spec files (*.spec.kex), the "
              "REPL, or with --allow-mocks");
}

auto Evaluator::setArgs(std::vector<std::string> args) -> void {
    m_scriptArgs = std::move(args);
}

auto Evaluator::setModuleRoots(std::vector<std::string> roots) -> void {
    m_moduleRoots = std::move(roots);
}

auto Evaluator::output() const -> const std::string& {
    return m_output;
}

auto Evaluator::execTopLevel(const ast::TopLevelItem& item) -> void {
    std::visit(
        [this](const auto& node) {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<ast::ModuleDef>>) {
                execModule(*node);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::FunctionDef>>) {
                execFunctionDef(*node);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::MakeDef>>) {
                execMakeDef(*node);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::RecordDef>>) {
                execRecordDef(*node);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::TypeDef>>) {
                execTypeDef(*node);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::TraitDef>>) {
                execTraitDef(*node, "");
            } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::CompiledBlock>>) {
                execCompiledBlock(*node);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::UsingBlock>>) {
                execUsingBlock(*node);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::TypeAnnotation>>) {
                registerRuntimeSignature(*node, "", false);
            }
        },
        item);
}

auto Evaluator::execUsingBlock(const ast::UsingBlock& block, const std::string& moduleScope)
    -> void {
    std::string moduleName = block.module.dotted();
    auto imported = m_moduleRegistry.find(moduleName);
    if (imported == m_moduleRegistry.end()) {
        moduleName = ensureModuleLoaded(moduleName, block.location, moduleScope);
        imported = m_moduleRegistry.find(moduleName);
        if (imported == m_moduleRegistry.end()) {
            throw RuntimeError("unknown module: " + moduleName, block.location);
        }
    }

    const bool scoped = !block.body.empty();
    if (scoped) {
        pushEnv();
    }
    // Records the import for the names it brings into scope — after pushEnv,
    // so a `using M do ... end` ends with its block.
    if (m_usingModules.empty()) {
        m_usingModules.emplace_back();
    }
    m_usingModules.back().insert(moduleName);
    try {
        for (const auto& [name, value] : imported->second.exports) {
            // `as:` alone imports nothing.
            if (block.alias && block.onlyNames.empty()) {
                break;
            }
            if (!block.onlyNames.empty() &&
                std::find(block.onlyNames.begin(), block.onlyNames.end(), name) ==
                    block.onlyNames.end()) {
                continue;
            }
            if (std::find(block.exceptNames.begin(), block.exceptNames.end(), name) !=
                block.exceptNames.end()) {
                continue;
            }
            const auto binding =
                scoped || moduleScope.empty() ? name : kex::mangle::qualify(moduleScope, name);
            defineImported(
                binding, name, moduleName, !block.onlyNames.empty(), scoped ? "" : moduleScope,
                value, block.location);
        }
        if (block.alias) {
            const auto binding = scoped || moduleScope.empty()
                                     ? *block.alias
                                     : kex::mangle::qualify(moduleScope, *block.alias);
            defineImported(
                binding, *block.alias, moduleName, true, scoped ? "" : moduleScope,
                Value::module(moduleName), block.location);
        }
        for (const auto& expression : block.body) {
            if (expression) {
                eval(*expression);
            }
        }
    } catch (...) {
        if (scoped) {
            popEnv();
        }
        throw;
    }
    if (scoped) {
        popEnv();
    }
}

auto Evaluator::execModule(const ast::ModuleDef& mod, const std::string& parentModule) -> void {
    const auto moduleName = moduleRunName(mod, parentModule);
    // Publish the module shell before its body so a dependency cycle can see
    // already-known module identity while definitions are still registering.
    m_moduleRegistry.try_emplace(moduleName, ModuleEntry{});
    // The types this module declares — a `make` for one of them is that type's
    // own interface, not a patch of someone else's (see execMakeDefFor).
    kex::collectDeclaredTypeNames(mod.body, m_moduleDeclaredTypes[moduleName]);
    kex::collectDeclaredRecordNames(mod.body, m_moduleDeclaredRecords[moduleName]);
    kex::collectNestedRecordPaths(mod.body, m_moduleDeclaredRecords[moduleName], moduleName);
    if (mod.isCapability) {
        auto& members = m_capabilityMembers[moduleName];
        for (const auto& item : mod.body) {
            if (const auto* function = std::get_if<std::unique_ptr<ast::FunctionDef>>(&item)) {
                members.insert((*function)->name);
            } else if (
                const auto* required = std::get_if<std::unique_ptr<ast::TypeAnnotation>>(&item)) {
                members.insert((*required)->name);
            }
        }
    }
    std::unordered_set<std::string> publicNames;
    for (const auto& item : mod.body) {
        std::visit(
            [&publicNames, &moduleName](const auto& node) {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, std::unique_ptr<ast::FunctionDef>>) {
                    publicNames.insert(node->name);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::RecordDef>>) {
                    publicNames.insert(node->name);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::TypeDef>>) {
                    publicNames.insert(node->name);
                    if (auto constructors = kex::typeConstructors(*node)) {
                        for (const auto& constructor : *constructors) {
                            publicNames.insert(constructor.name);
                        }
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::ModuleDef>>) {
                    auto shortName = node->name;
                    auto prefixLen = moduleName.size() + 1;
                    if (shortName.size() > prefixLen && shortName.rfind(moduleName + ".", 0) == 0) {
                        shortName = shortName.substr(prefixLen);
                    }
                    publicNames.insert(shortName);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::VisibilityBlock>>) {
                    // A private block's names are the module's own: not exported.
                    // Who may name them is the checker's to decide.
                    if (!node->isPublic) {
                        return;
                    }
                    for (const auto& visible : node->items) {
                        if (const auto* function =
                                std::get_if<std::unique_ptr<ast::FunctionDef>>(&visible)) {
                            publicNames.insert((*function)->name);
                        } else if (
                            const auto* record =
                                std::get_if<std::unique_ptr<ast::RecordDef>>(&visible)) {
                            publicNames.insert((*record)->name);
                        } else if (
                            const auto* typeDef =
                                std::get_if<std::unique_ptr<ast::TypeDef>>(&visible)) {
                            publicNames.insert((*typeDef)->name);
                            if (auto constructors = kex::typeConstructors(**typeDef)) {
                                for (const auto& constructor : *constructors) {
                                    publicNames.insert(constructor.name);
                                }
                            }
                        }
                    }
                }
            },
            item);
    }
    const auto hasPublicNative = [this](const std::string& name) {
        auto value = m_globalEnv->get(name);
        auto* function = value ? std::get_if<FunctionValue>(&value->data) : nullptr;
        return function && function->native && !m_functionDefs.contains(name);
    };
    for (const auto& item : mod.body) {
        std::visit(
            [this, &moduleName, &hasPublicNative](const auto& node) {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, std::unique_ptr<ast::FunctionDef>>) {
                    auto nativeName = kex::mangle::qualify(moduleName, node->name);
                    // Only an explicit PUBLIC native binding may own a public
                    // module slot. A same-named private intrinsic is the runtime
                    // target of the Kex wrapper, not a reason to suppress it.
                    // Public-only helpers (and intentionally native-wins module
                    // functions such as variadic IO calls) remain preserved.
                    if (!hasPublicNative(nativeName)) {
                        execFunctionDef(*node, moduleName);
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::ModuleDef>>) {
                    execModule(*node, moduleName);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::TypeDef>>) {
                    execTypeDef(*node, moduleName);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::RecordDef>>) {
                    execRecordDef(*node, moduleName);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::MakeDef>>) {
                    execMakeDef(*node, moduleName);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::VisibilityBlock>>) {
                    execVisibilityBlock(*node, moduleName);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::TraitDef>>) {
                    execTraitDef(*node, moduleName);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::CompiledBlock>>) {
                    execCompiledBlock(*node, moduleName);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::UsingBlock>>) {
                    const auto target = node->module.dotted();
                    if (node->body.empty() && m_declaredModules.contains(target) &&
                        !m_moduleRegistry.contains(target)) {
                        m_pendingUsings.push_back({moduleName, node.get()});
                    } else {
                        execUsingBlock(*node, moduleName);
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::ExportDecl>>) {
                    m_pendingExports.push_back({moduleName, node.get()});
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::TypeAnnotation>>) {
                    registerRuntimeSignature(*node, moduleName, false);
                }
            },
            item);
    }

    ModuleEntry entry;
    auto& standing = m_moduleRegistry[moduleName];
    entry.submodules = std::move(standing.submodules);
    // A module whose files are split (net/socket/*.kex are each `module
    // Net.Socket`) keeps what its earlier files exported.
    if (!standing.parentOnly) {
        entry.exports = std::move(standing.exports);
    }
    const auto prefix = moduleName + std::string(kex::mangle::kSeparator);
    for (const auto& name : publicNames) {
        const auto qualified = prefix + name;
        if (auto value = m_env->get(qualified)) {
            entry.exports.insert_or_assign(name, std::move(value));
        }
    }
    m_moduleRegistry[moduleName] = std::move(entry);

    // Make each segment of a qualified module path available to the existing
    // namespace dispatcher. For `Http.Router.get()`, `Http` resolves to a
    // ModuleValue and `Http::Router` resolves to the nested ModuleValue.
    size_t dot = moduleName.find('.');
    if (dot == std::string::npos) {
        // Preserve public constants that deliberately share a namespace name
        // (notably the ENV Map). This is public binding ownership, not an
        // intrinsic capability check.
        auto existing = m_env->get(moduleName);
        if (!existing || std::holds_alternative<ModuleValue>(existing->data)) {
            m_env->define(moduleName, Value::module(moduleName));
        }
    } else {
        const auto parent = moduleName.substr(0, dot);
        m_env->define(parent, Value::module(parent));
        while (dot != std::string::npos) {
            const auto next = moduleName.find('.', dot + 1);
            const auto child = moduleName.substr(dot + 1, next - dot - 1);
            const auto qualified = moduleName.substr(0, next);
            const auto owner = moduleName.substr(0, dot);
            // A value the owner declared under the same name keeps it: the
            // constructor `Net.DNS` beside the module `Net.DNS`, which a
            // dotted call still finds through the registry.
            const auto segment = kex::mangle::qualify(owner, child);
            if (auto standing = m_env->get(segment);
                !standing || std::holds_alternative<ModuleValue>(standing->data)) {
                m_env->define(segment, Value::module(qualified));
            }
            auto [parentEntry, created] = m_moduleRegistry.try_emplace(owner);
            if (created) {
                parentEntry->second.parentOnly = true;
            }
            parentEntry->second.submodules[child] = qualified;
            dot = next;
        }
    }

    std::vector<std::string> moduleImports;
    for (const auto& [name, _] : m_moduleImportOrigins) {
        if (name.rfind(prefix, 0) == 0) {
            moduleImports.push_back(name);
        }
    }
    for (const auto& name : moduleImports) {
        m_env->erase(name);
        m_moduleImportOrigins.erase(name);
    }
}

// The trait a name written in `scope` refers to, by the checker's rules
// (kex::resolveTraitName), or "" when it is none. `lastResort` as there: an
// `implement:` list may name a trait exactly one module declares.
auto Evaluator::traitIdentityOf(
    const std::string& written, const std::string& scope, bool lastResort) const -> std::string {
    if (written.empty()) {
        return {};
    }
    std::vector<std::string> imported;
    for (auto frame = m_usingModules.rbegin(); frame != m_usingModules.rend(); ++frame) {
        imported.insert(imported.end(), frame->begin(), frame->end());
    }
    const auto known = [this](const std::string& name) { return m_traitFunctions.count(name) > 0; };
    const auto eachKnown = [&](const auto& visit) {
        if (!lastResort) {
            return;
        }
        for (const auto& [name, _] : m_traitFunctions) {
            visit(name);
        }
    };
    const auto resolved = kex::resolveTraitName(written, scope, imported, known, eachKnown);
    return known(resolved) ? resolved : std::string{};
}

auto Evaluator::traitWithRequired(const std::string& trait) const -> std::vector<std::string> {
    std::vector<std::string> traits{trait};
    for (std::size_t next = 0; next < traits.size(); ++next) {
        const auto found = m_traitRequires.find(traits[next]);
        if (found == m_traitRequires.end()) {
            continue;
        }
        const auto& [scope, written] = found->second;
        for (const auto& name : written) {
            const auto identity = traitIdentityOf(name, scope, true);
            if (!identity.empty() &&
                std::find(traits.begin(), traits.end(), identity) == traits.end()) {
                traits.push_back(identity);
            }
        }
    }
    return traits;
}

auto Evaluator::execTraitDef(const ast::TraitDef& def, const std::string& moduleScope) -> void {
    // Known by its identity: `Geo.Shape` inside `module Geo`, so a `Shape`
    // another module declares is a different trait.
    const auto identity = kex::traitIdentity(moduleScope, def.name);
    auto& required = m_traitFunctions[identity];
    required.clear();
    m_traitRequires[identity] = {moduleScope, def.requiredTraits};
    for (const auto& item : def.body) {
        if (auto* annotation = std::get_if<std::unique_ptr<ast::TypeAnnotation>>(&item);
            annotation && *annotation) {
            required.push_back((*annotation)->name);
        }
    }
    // Register default function implementations from the trait body under
    // the trait name so `make X, implement: Trait` can inherit them.
    for (const auto& item : def.body) {
        if (auto* fn = std::get_if<std::unique_ptr<ast::FunctionDef>>(&item)) {
            execFunctionDef(**fn, identity, true);
        }
    }
}

auto Evaluator::execCompiledBlock(const ast::CompiledBlock& block, const std::string& moduleScope)
    -> void {
    // Execute compiled block items as if they were regular module items.
    // The interpreter doesn't distinguish compile-time vs runtime evaluation;
    // function defs and make blocks are simply registered in the environment.
    for (const auto& item : block.items) {
        std::visit(
            [this, &moduleScope](const auto& node) {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, std::unique_ptr<ast::FunctionDef>>) {
                    execFunctionDef(*node, moduleScope);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::MakeDef>>) {
                    execMakeDef(*node, moduleScope);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::RecordDef>>) {
                    execRecordDef(*node, moduleScope);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::TypeDef>>) {
                    execTypeDef(*node, moduleScope);
                } else if constexpr (std::is_same_v<T, ast::ExprPtr>) {
                    if (node) {
                        const auto saved = m_currentModule;
                        m_currentModule = moduleScope;
                        try {
                            eval(*node);
                        } catch (...) {
                            m_currentModule = saved;
                            throw;
                        }
                        m_currentModule = saved;
                    }
                }
            },
            item);
    }
}

auto Evaluator::execTypeDef(const ast::TypeDef& def, const std::string& moduleScope) -> void {
    if (def.isDistinct || !def.variants) {
        m_erasedReceiverTypes.insert(def.name);
        if (!moduleScope.empty()) {
            m_erasedReceiverTypes.insert(moduleScope + "." + def.name);
        }
    }
    // Register sum-type variant constructors. Zero-arg variants (Fizz,
    // None, ...) are stored directly as VariantValue in the environment.
    // With-arg constructors (Just(A), Ok(A), ...) are registered as
    // callable functions that build a VariantValue with a positional args
    // list. Both kinds get an entry in m_variantParent so `make TypeName
    // do ... end` function dispatch can map the variant tag back to the
    // declaring type.
    //
    // Skip transparent type aliases (single bare TypeName, e.g.
    // `type FilePath = String`) — they declare a name for an existing
    // type rather than introducing new variant constructors.
    // Remember what an alias stands for. Only single-target aliases — a bare
    // name (`type FilePath = String`) or a callable shape
    // (`type Handler = Request -> Response`) — since those are the ones a
    // parameter annotation names when the runtime has no such type of its
    // own to match against — as a distinct type is, erased to its backing.
    if (def.variants && def.variants->size() == 1 && (*def.variants)[0]) {
        const auto& only = (*def.variants)[0];
        if (std::holds_alternative<ast::FunctionType>(only->kind) ||
            std::holds_alternative<ast::BlockType>(only->kind) ||
            std::holds_alternative<ast::TypeQuery>(only->kind) ||
            kex::isTransparentTypeAlias(def) || (def.isDistinct && def.typeParams.empty())) {
            // `type Tick = Tick` in a nested module means the enclosing one,
            // whose entry stays: naming itself, it was followed without end.
            const auto* named = std::get_if<ast::TypeName>(&only->kind);
            if (!named || named->parts.size() != 1 || named->parts.front() != def.name) {
                m_typeAliases[def.name] = only.get();
            }
        }
    }
    if (const auto* target = kex::aliasTarget(def)) {
        m_declaredAliases[def.name] = target;
    }
    if (def.variants) {
        // A union of types declares no constructors (kex::isTypeUnion).
        if (kex::isTransparentTypeAlias(def) || kex::isTypeUnion(def)) {
            return;
        }
        // A distinct type is erased to its backing type, as on the BEAM: no
        // constructors of its own, and its name as a value is the backing
        // type's token, so `.to(UserId)` and `Type.of(UserId)` read the
        // backing type.
        if (def.isDistinct) {
            const auto* target = kex::aliasTarget(def);
            const auto* named = target ? std::get_if<ast::TypeName>(&target->kind) : nullptr;
            const auto key =
                moduleScope.empty() ? def.name : kex::mangle::qualify(moduleScope, def.name);
            if (m_env->get(key)) {
                return;
            }
            // The backing's token as written (`Accounts.Inner` is
            // `Accounts::Inner`), then by its last segment. A backing declared
            // further down has no token yet; the type's own stands in, as it
            // did before distinct types were erased.
            ValuePtr token;
            if (named && !named->parts.empty()) {
                std::string qualified;
                for (const auto& part : named->parts) {
                    if (!qualified.empty()) {
                        qualified += kex::mangle::kSeparator;
                    }
                    qualified += part;
                }
                token = m_env->get(qualified);
                if (!token) {
                    token = m_env->get(named->parts.back());
                }
            }
            m_env->define(key, token ? token : Value::record(def.name, {}));
            return;
        }
        // The type's own name as a value is its token, as a record's is (see
        // execRecordDef): `select(as: Kind)` passes it, and `Type.of` reads
        // the type off it (kexhq/kex#509). Named as its values' parentType
        // is, and as the BEAM registers it: bare. Bound before the
        // constructors, so a constructor spelled like its type
        // (`type Box = Box(Integer)`) keeps the name.
        // Only a free name: a module of the same spelling (`List`) keeps it,
        // and so does a constructor visible from outside — `JSON.Error`
        // must not take `Error(...)` from the code of module JSON.
        if (const auto key =
                moduleScope.empty() ? def.name : kex::mangle::qualify(moduleScope, def.name);
            !m_env->get(key) && !m_env->get(def.name)) {
            m_env->define(key, Value::record(def.name, {}));
        }
        const auto identity = kex::mangle::qualify(moduleScope, def.name);
        if (!moduleScope.empty()) {
            m_typeModules[identity] = moduleScope;
        }
        auto& declared = m_adtVariants[identity];
        declared.clear();
        for (const auto& variant : *def.variants) {
            if (!variant) {
                continue;
            }
            declared.push_back(variant.get());
            std::string variantName;
            size_t arity = 0;
            if (auto* generic = std::get_if<ast::GenericType>(&variant->kind)) {
                if (generic->name.parts.empty()) {
                    continue;
                }
                variantName = generic->name.parts.back();
                arity = generic->args.size();
            } else if (auto* plain = std::get_if<ast::TypeName>(&variant->kind)) {
                if (plain->parts.empty()) {
                    continue;
                }
                variantName = plain->parts.back();
            } else {
                continue;
            }

            m_variantParent[variantName] = identity;

            if (arity == 0) {
                const auto binding = moduleScope.empty()
                                         ? variantName
                                         : kex::mangle::qualify(moduleScope, variantName);
                m_env->define(binding, Value::variant(variantName, identity));
                continue;
            }
            auto val = std::make_shared<Value>();
            val->data = FunctionValue{
                variantName,
                [variantName, identity, arity](std::vector<ValuePtr> args) -> ValuePtr {
                    std::vector<ValuePtr> varArgs;
                    for (size_t i = 0; i < arity; i++) {
                        varArgs.push_back(i < args.size() ? args[i] : Value::none());
                    }
                    return Value::variant(variantName, identity, std::move(varArgs));
                }};
            const auto binding =
                moduleScope.empty() ? variantName : kex::mangle::qualify(moduleScope, variantName);
            m_env->define(binding, val);
        }
    }
}

auto Evaluator::execRecordDef(const ast::RecordDef& def, const std::string& moduleScope) -> void {
    const auto typeName = moduleScope.empty() ? def.name : moduleScope + "." + def.name;
    {
        std::vector<std::string> order;
        order.reserve(def.fields.size());
        for (const auto& field : def.fields) {
            order.push_back(field.name);
        }
        registerRecordFieldOrder(typeName, std::move(order));
    }
    if (moduleScope.empty()) {
        m_env->define(def.name, Value::record(typeName, {}));
        m_recordDefs[def.name] = &def;
    }
    if (!moduleScope.empty()) {
        const auto scoped = kex::mangle::qualify(moduleScope, def.name);
        m_env->define(scoped, Value::record(typeName, {}));
        m_recordDefs[scoped] = &def;
        m_recordDefs[typeName] = &def;

        // The names this module (and every module enclosing it) had imported
        // are what a field default was written against. They are live now and
        // gone by the time some other package constructs the record.
        RecordScope captured;
        captured.module = moduleScope;
        for (auto scope = moduleScope; !scope.empty();) {
            const auto prefix = scope + std::string(kex::mangle::kSeparator);
            for (const auto& [name, _] : m_moduleImportOrigins) {
                if (name.rfind(prefix, 0) == 0) {
                    if (auto value = m_env->get(name)) {
                        captured.imports.push_back({name, std::move(value)});
                    }
                }
            }
            const auto dot = scope.rfind('.');
            if (dot == std::string::npos) {
                break;
            }
            scope.resize(dot);
        }
        m_recordScopes[typeName] = captured;
        m_recordScopes[scoped] = std::move(captured);
    }
}

auto Evaluator::evalFieldDefault(const std::string& typeName, const ast::Expr& value) -> ValuePtr {
    auto scope = m_recordScopes.find(typeName);
    if (scope == m_recordScopes.end()) {
        return eval(value);
    }

    struct ModuleScopeGuard {
        std::string& current;
        std::string saved;
        ~ModuleScopeGuard() {
            current = std::move(saved);
        }
    } guard{m_currentModule, m_currentModule};
    m_currentModule = scope->second.module;
    pushEnv();
    for (const auto& [name, imported] : scope->second.imports) {
        m_env->define(name, imported);
    }
    try {
        auto result = eval(value);
        popEnv();
        return result;
    } catch (...) {
        popEnv();
        throw;
    }
}

auto Evaluator::resolveRecordTypeName(const std::string& name) const -> std::string {
    if (name.find('.') != std::string::npos && m_recordDefs.count(name)) {
        return name;
    }
    // Follow namespace values rather than tagging alias/re-export spellings
    // as new records (`Geo.Circle` and `App.Geometry.Circle`).
    if (const auto dot = name.find('.'); dot != std::string::npos) {
        auto value = m_env->get(name.substr(0, dot));
        auto offset = dot + 1;
        while (value && offset < name.size()) {
            const auto* module = std::get_if<ModuleValue>(&value->data);
            if (!module) {
                break;
            }
            const auto entry = m_moduleRegistry.find(module->name);
            if (entry == m_moduleRegistry.end()) {
                break;
            }
            const auto next = name.find('.', offset);
            const auto member = name.substr(offset, next - offset);
            if (auto found = entry->second.exports.find(member);
                found != entry->second.exports.end()) {
                value = found->second;
            } else if (auto child = entry->second.submodules.find(member);
                       child != entry->second.submodules.end()) {
                value = Value::module(child->second);
            } else {
                break;
            }
            if (next == std::string::npos) {
                if (const auto* record = std::get_if<RecordValue>(&value->data)) {
                    if (record->fields.empty() && m_recordDefs.count(record->typeName)) {
                        return record->typeName;
                    }
                }
                break;
            }
            offset = next + 1;
        }
    }
    if (!m_currentModule.empty()) {
        auto scope = m_currentModule;
        while (!scope.empty()) {
            const auto candidate = scope + "." + name;
            if (m_recordDefs.count(candidate)) {
                return candidate;
            }
            const auto dot = scope.rfind('.');
            if (dot == std::string::npos) {
                break;
            }
            scope.resize(dot);
        }
    }
    if (auto value = m_env->get(name)) {
        if (const auto* record = std::get_if<RecordValue>(&value->data)) {
            if (record->fields.empty() && m_recordDefs.count(record->typeName)) {
                return record->typeName;
            }
        }
    }
    // An imported record may be written partially qualified: `Router.Config`
    // inside `using Http` is `Http.Router.Config`. Getting this wrong is not
    // a lookup miss but a wrong VALUE — the construction would carry an
    // unknown type name, skip its field defaults, and then look like a
    // namespace placeholder to function dispatch.
    for (auto scope = m_usingModules.rbegin(); scope != m_usingModules.rend(); ++scope) {
        for (const auto& imported : *scope) {
            if (m_recordDefs.count(imported + "." + name)) {
                return imported + "." + name;
            }
        }
    }
    if (m_recordDefs.count(name)) {
        return name;
    }
    // Last resort: an unambiguous suffix match. Ambiguity is the case that
    // module-qualified identity exists to keep apart, so it stays unresolved.
    const auto suffix = "." + name;
    std::string unique;
    for (const auto& [candidate, _] : m_recordDefs) {
        if (candidate.size() <= suffix.size() ||
            candidate.compare(candidate.size() - suffix.size(), suffix.size(), suffix) != 0) {
            continue;
        }
        if (!unique.empty() && unique != candidate) {
            return name;
        }
        unique = candidate;
    }
    if (!unique.empty()) {
        return unique;
    }
    return name;
}

auto Evaluator::execVisibilityBlock(
    const ast::VisibilityBlock& block,
    const std::string& typeScope,
    bool hasImplicitReceiver,
    const std::string& enclosingModule) -> void {
    std::unordered_set<std::string> importsBefore;
    const auto prefix =
        typeScope.empty() ? std::string{} : typeScope + std::string(kex::mangle::kSeparator);
    for (const auto& [name, _] : m_moduleImportOrigins) {
        if (!prefix.empty() && name.rfind(prefix, 0) == 0) {
            importsBefore.insert(name);
        }
    }

    // A `private do` directly inside a module carries the module in typeScope;
    // one inside a `make` body is already handed the module explicitly.
    const auto& module =
        !enclosingModule.empty() || hasImplicitReceiver ? enclosingModule : typeScope;

    for (const auto& item : block.items) {
        std::visit(
            [this, &typeScope, hasImplicitReceiver, &module, &block](const auto& node) {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, std::unique_ptr<ast::FunctionDef>>) {
                    if (hasImplicitReceiver && node) {
                        m_makeModules[node.get()] = {module, !block.isPublic};
                    }
                    execFunctionDef(*node, typeScope, hasImplicitReceiver, module);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::MakeDef>>) {
                    execMakeDef(*node, module);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::TypeDef>>) {
                    execTypeDef(*node, typeScope);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::RecordDef>>) {
                    // Declared in the module like any other of its records, so a
                    // `make` for it finds the same identity (#495).
                    execRecordDef(*node, module);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::UsingBlock>>) {
                    execUsingBlock(*node, typeScope);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::TypeAnnotation>>) {
                    registerRuntimeSignature(*node, typeScope, hasImplicitReceiver);
                }
            },
            item);
    }
    if (!prefix.empty()) {
        std::vector<std::string> scopedImports;
        for (const auto& [name, _] : m_moduleImportOrigins) {
            if (name.rfind(prefix, 0) == 0 && !importsBefore.contains(name)) {
                scopedImports.push_back(name);
            }
        }
        for (const auto& name : scopedImports) {
            m_env->erase(name);
            m_moduleImportOrigins.erase(name);
        }
    }
}

auto Evaluator::execFunctionDef(
    const ast::FunctionDef& def,
    const std::string& typeScope,
    bool hasImplicitReceiver,
    const std::string& enclosingModule) -> void {
    // `let X = X` in a module aliases an outer X. Bind the value it names
    // right now rather than leaving a body to re-resolve at call time: after
    // `using M`, the bare name refers to THIS binding, so a lazy body would
    // read itself — unbounded recursion, and the interpreter has no call-depth
    // guard to turn that into a diagnostic. Folding it also makes the alias
    // genuinely the same value, so it matches the same patterns as the
    // original rather than merely evaluating to something equal.
    if (!hasImplicitReceiver && !typeScope.empty() && def.clauses.size() == 1) {
        const auto& clause = def.clauses[0];
        if (!clause.hasParamList && clause.params.empty() && clause.body.size() == 1 &&
            clause.body[0]) {
            const auto& referenced = clause.body[0]->kind;
            const auto* upper = std::get_if<ast::UpperIdentifier>(&referenced);
            const auto* lower = std::get_if<ast::Identifier>(&referenced);
            const auto name = upper ? upper->name : lower ? lower->name : std::string{};
            if (name == def.name) {
                if (auto aliased = m_env->get(def.name)) {
                    m_env->define(kex::mangle::qualify(typeScope, def.name), std::move(aliased));
                    return;
                }
            }
        }
    }

    // Collect clauses: if there's already a function with this name, merge
    auto existing = m_env->get(def.name);
    std::vector<const ast::FunctionClause*> allClauses;

    // Get clauses from existing definition if it's the same function
    if (existing) {
        if (auto* fv = std::get_if<FunctionValue>(&existing->data)) {
            if (fv->name == def.name && fv->native) {
                // It's a previous definition with clauses stored in the closure
                // We'll rebuild with all clauses
            }
        }
    }

    // We store pointers to all known clauses for this function
    // Since the AST is stable, we collect them via a vector in the closure
    // For multi-def functions, each call to execFunctionDef appends
    struct ClauseStore {
        std::vector<const ast::FunctionDef*> defs;
    };
    auto store = std::make_shared<ClauseStore>();

    // If existing, retrieve its store
    if (existing) {
        // Can't easily retrieve — just rebuild from this def
    }

    store->defs.push_back(&def);

    // Register under mangled name if in a type scope
    std::string regName = def.name;
    if (!typeScope.empty()) {
        regName = kex::mangle::qualify(typeScope, def.name);
    }

    m_functionDefs[regName].push_back(&def);
    (hasImplicitReceiver ? m_receiverDefs : m_receiverlessDefs)[regName].insert(&def);
    if (hasImplicitReceiver) {
        if (m_functionDefs[regName].size() == 1) {
            m_makeOnlyFunctions.insert(regName);
        }
    } else {
        m_makeOnlyFunctions.erase(regName);
    }
    for (const auto& clause : def.clauses) {
        auto& owners = m_clauseOwners[&clause];
        if (std::find(owners.begin(), owners.end(), regName) == owners.end()) {
            owners.push_back(regName);
        }
    }
    // The module's own definition, not an import of the same name: `using
    // Digest` inside `module Tool` must not keep answering `Tool.sha256` once
    // Tool defines its own `sha256` (kexhq/kex#103).
    if (!hasImplicitReceiver && !typeScope.empty()) {
        m_moduleImportOrigins.erase(regName);
    }

    // Capture regName by value so the closure always looks up the current
    // vector from the map — avoids a dangling pointer when unordered_map
    // rehashes after a new key is inserted for a different function.
    auto funcValue = std::make_shared<Value>();
    // Module functions are namespaced but have no implicit receiver. Only
    // functions scoped to a make/record type use the UFCS receiver slot, so
    // for those `typeScope` names the receiver and the module — the scope that
    // decides which `private do` helpers are reachable — arrives separately.
    const std::string moduleScope = hasImplicitReceiver ? enclosingModule : typeScope;
    bool isFunction = hasImplicitReceiver;
    auto capturedImports = std::make_shared<CapturedImports>();
    if (!moduleScope.empty()) {
        const auto prefix = moduleScope + std::string(kex::mangle::kSeparator);
        Environment::Imports imports;
        for (const auto& [name, _] : m_moduleImportOrigins) {
            if (name.rfind(prefix, 0) == 0) {
                if (auto value = m_env->get(name)) {
                    imports.emplace(name, std::move(value));
                }
            }
        }
        if (!imports.empty()) {
            capturedImports->names =
                std::make_shared<const Environment::Imports>(std::move(imports));
        }
    }
    funcValue->data = FunctionValue{
        def.name,
        [this, regName, isFunction, moduleScope,
         capturedImports](std::vector<ValuePtr> args) -> ValuePtr {
            struct ModuleScopeGuard {
                std::string& current;
                std::string saved;
                ~ModuleScopeGuard() {
                    current = std::move(saved);
                }
            } guard{m_currentModule, m_currentModule};
            if (!moduleScope.empty()) {
                m_currentModule = moduleScope;
            }
            std::set<std::string> typedSignatures;
            for (const auto* candidateDef : m_functionDefs.at(regName)) {
                for (const auto& candidateClause : candidateDef->clauses) {
                    std::string signature;
                    for (const auto& param : candidateClause.params) {
                        signature += "|";
                        const auto* declared = dispatchParamType(param);
                        signature +=
                            declared ? ast::typeText(*declared, ast::TypeSpelling::Overload) : "*";
                    }
                    typedSignatures.insert(std::move(signature));
                }
            }
            const bool dispatchByParamType = typedSignatures.size() > 1;
            // A parameter declared `This` is the receiver's own type: read by
            // runtimeTypeMatches while these clauses are tried, for this call.
            const ThisTypeScope thisTypeScope{
                m_dispatchThisType,
                std::exchange(
                    m_dispatchThisType,
                    isFunction && !args.empty() ? dispatchTypeName(args[0]) : std::string{})};
            // With several declared signatures sharing this name, argument types
            // are supposed to pick the clause — but a clause declaring NO types
            // passed that filter untouched, and the prelude's definitions load
            // before a user module's. So an untyped prelude clause answered
            // first and swallowed the call meant for the user's typed overload
            // registered under the same mangled name: `this.sum(this)` inside
            // `make [Book]` ran the prelude's `sum` and returned 0 instead of
            // the block's own function (kexhq/kex#292). When some clause's
            // declared parameter types match the arguments, clauses that do not
            // fully declare (or do not match) step aside — untyped clauses stay
            // the fallback they always were.
            const auto clauseArgOffset = [&](const ast::FunctionClause& clause) {
                const bool firstIsThis = ast::takesReceiverPattern(clause);
                size_t required = 0;
                for (const auto& param : clause.params) {
                    if (!param.defaultValue) {
                        required++;
                    }
                }
                if (!firstIsThis && isFunction && !args.empty() &&
                    (args.size() == required + 1 || args.size() > clause.params.size())) {
                    return static_cast<size_t>(1);
                }
                return static_cast<size_t>(0);
            };
            const auto fullyTypeMatches = [&](const ast::FunctionClause& clause) {
                const auto offset = clauseArgOffset(clause);
                if (clause.params.empty()) {
                    return false;
                }
                if (args.size() != offset + clause.params.size()) {
                    return false;
                }
                // Stricter than runtimeTypeMatches for LIST parameters, which
                // deliberately ignores the element type: preferring a typed
                // clause must not let `sum(books: [Book])` claim `[1, 2, 3]`.
                // An empty list answers to any element type.
                std::function<bool(const ValuePtr&, const ast::TypeExpr&)> strict =
                    [&](const ValuePtr& value, const ast::TypeExpr& type) -> bool {
                    if (auto* list = std::get_if<ast::ListType>(&type.kind)) {
                        if (!value || !std::holds_alternative<ListValue>(value->data)) {
                            return false;
                        }
                        if (!list->element) {
                            return true;
                        }
                        const auto& elements = std::get<ListValue>(value->data).elements;
                        for (const auto& element : elements) {
                            if (!strict(element, *list->element)) {
                                return false;
                            }
                        }
                        return true;
                    }
                    return runtimeTypeMatches(value, type);
                };
                for (size_t i = 0; i < clause.params.size(); ++i) {
                    const auto* declared = dispatchParamType(clause.params[i]);
                    if (!declared) {
                        return false;
                    }
                    if (!strict(args[i + offset], *declared)) {
                        return false;
                    }
                }
                return true;
            };
            bool preferTypeMatched = false;
            const ast::FunctionDef* typeMatchedDef = nullptr;
            if (dispatchByParamType) {
                for (const auto* funcDef : m_functionDefs.at(regName)) {
                    if (!funcDef) {
                        continue;
                    }
                    for (const auto& clause : funcDef->clauses) {
                        if (fullyTypeMatches(clause)) {
                            preferTypeMatched = true;
                            typeMatchedDef = funcDef;
                            break;
                        }
                    }
                    if (preferTypeMatched) {
                        break;
                    }
                }
            }
            // A make function always gets its receiver as args[0], and each
            // clause below guesses from its own arity whether that is what
            // args[0] is. Tried in source order, `[x].join` reached `join(sep)`
            // first, which took the list for `sep` and left `this` unbound, while
            // `sort` worked only because its nullary clause is written first. So
            // a clause that fits with args[0] as the receiver goes first.
            std::vector<std::pair<const ast::FunctionDef*, const ast::FunctionClause*>>
                orderedClauses;
            for (const auto* funcDef : m_functionDefs.at(regName)) {
                for (const auto& clause : funcDef->clauses) {
                    orderedClauses.emplace_back(funcDef, &clause);
                }
            }
            // A private function of another module's `make` block for this
            // type is that module's own: the caller, in its own module, gets
            // its own one (kexhq/kex#1444).
            const auto foreignPrivate = [&](const auto& entry) {
                const auto owner = m_makeModules.find(entry.first);
                return owner != m_makeModules.end() && owner->second.isPrivate &&
                       owner->second.module != guard.saved;
            };
            if (!std::all_of(orderedClauses.begin(), orderedClauses.end(), foreignPrivate)) {
                std::erase_if(orderedClauses, foreignPrivate);
            }
            // Of two modules' public ones, the caller's own answers first
            // (kexhq/kex#1457).
            std::stable_partition(
                orderedClauses.begin(), orderedClauses.end(), [&](const auto& entry) {
                    const auto owner = m_makeModules.find(entry.first);
                    return owner != m_makeModules.end() && owner->second.module == guard.saved;
                });
            // Of two modules' functions of one name, whether this is the one of
            // the module the checker selected and the type-matched one is not:
            // it keeps its place, though only the other writes its types on its
            // parameters (kexhq/kex#1457).
            const auto selectedOverTyped = [&](const ast::FunctionDef* candidate) {
                const auto* signature = m_selectedCall.signature;
                if (!signature || !m_selectedCall.name || *m_selectedCall.name != candidate->name) {
                    return false;
                }
                const auto own = m_makeModules.find(candidate);
                const auto typed = m_makeModules.find(typeMatchedDef);
                return own != m_makeModules.end() && typed != m_makeModules.end() &&
                       own->second.module == signature->makeModule &&
                       typed->second.module != signature->makeModule;
            };
            // Of a program's function and the standard library's under one
            // name, the one the checker selected answers first. No value says
            // which when they differ in what a list holds: `sum` of `make
            // [Book]` beside the prelude's of `[Number]`, on an empty list
            // above all. The prelude's loads first, so it took every call.
            const auto isSelected = [&](const ast::FunctionDef* candidate) {
                const auto* signature = m_selectedCall.signature;
                if (!signature || !m_selectedCall.name || *m_selectedCall.name != candidate->name) {
                    return false;
                }
                if (signature->clause) {
                    return std::any_of(
                        candidate->clauses.begin(), candidate->clauses.end(),
                        [&](const auto& clause) { return &clause == signature->clause; });
                }
                // Its signature is a line of its own, in the same file.
                return signature->declaredAt.line > 0 &&
                       signature->declaredAt.file == candidate->location.file &&
                       !kex::isStandardLibrarySource(candidate->location.file);
            };
            const ast::FunctionDef* selectedDef = nullptr;
            if (m_functionDefs.at(regName).size() > 1) {
                for (const auto& [candidate, _] : orderedClauses) {
                    if (isSelected(candidate)) {
                        selectedDef = candidate;
                        break;
                    }
                }
            }
            if (selectedDef) {
                std::stable_partition(
                    orderedClauses.begin(), orderedClauses.end(), [&](const auto& entry) {
                        return entry.first->location.file == selectedDef->location.file;
                    });
            }
            // A `make` block's overloads are a function each: of ones no value
            // tells apart, the one the checker selected.
            if (selectedDef) {
                if (const auto* rivals = m_programs.rivalsOf(*selectedDef)) {
                    std::erase_if(orderedClauses, [&](const auto& entry) {
                        return std::ranges::find(*rivals, entry.first) != rivals->end();
                    });
                }
            }
            // The overload the checker selected, among ones no value can tell
            // apart: only its clauses (kexhq/kex#1409).
            if (m_selectedOverload) {
                for (const auto* candidate : m_functionDefs.at(regName)) {
                    const auto* overloads = m_programs.inseparableOverloadsOf(*candidate);
                    if (!overloads) {
                        continue;
                    }
                    const auto chosen = std::find_if(
                        overloads->begin(), overloads->end(), [&](const auto& overload) {
                            return std::find(
                                       overload.begin(), overload.end(), m_selectedOverload) !=
                                   overload.end();
                        });
                    if (chosen != overloads->end()) {
                        m_selectedOverload = nullptr;
                        std::erase_if(orderedClauses, [&](const auto& entry) {
                            return entry.first == candidate &&
                                   std::find(chosen->begin(), chosen->end(), entry.second) ==
                                       chosen->end();
                        });
                        break;
                    }
                }
            }
            // With no call the checker bound (`~f`), a trait takes what no
            // concrete type does.
            else if (dispatchByParamType) {
                std::stable_partition(
                    orderedClauses.begin(), orderedClauses.end(),
                    [&](const auto& entry) { return !clauseTakesTrait(*entry.second); });
            }
            // Whether a definition under this name takes the receiver: a
            // module function filed beside a make block's (`Date.tomorrow()`
            // beside `date.tomorrow`) does not, whichever was defined last.
            const auto withReceiver = m_receiverDefs.find(regName);
            const auto withoutReceiver = m_receiverlessDefs.find(regName);
            const auto takesReceiver = [&](const ast::FunctionDef* candidate) {
                const bool receiver =
                    withReceiver != m_receiverDefs.end() && withReceiver->second.count(candidate);
                const bool receiverless = withoutReceiver != m_receiverlessDefs.end() &&
                                          withoutReceiver->second.count(candidate);
                return receiver == receiverless ? isFunction : receiver;
            };
            // Whether the function takes its receiver as its first parameter: its
            // first clause matches it by a pattern (`@Hero { health: 0 }`).
            // Lowering decides that for the whole function (lowerMake).
            const auto receiverByPattern = [&](const ast::FunctionDef* candidate) {
                const auto& defs = m_functionDefs.at(regName);
                const auto first = std::find_if(defs.begin(), defs.end(), takesReceiver);
                return takesReceiver(candidate) && first != defs.end() &&
                       !(*first)->clauses.empty() &&
                       ast::takesReceiverPattern((*first)->clauses.front());
            };
            const bool anyTakesReceiver = isFunction || withReceiver != m_receiverDefs.end();
            if (anyTakesReceiver) {
                std::stable_partition(
                    orderedClauses.begin(), orderedClauses.end(), [&](const auto& entry) {
                        const auto& params = entry.second->params;
                        size_t required = 0;
                        for (const auto& param : params) {
                            if (!param.defaultValue) {
                                required++;
                            }
                        }
                        // An `@Pat` first parameter is the receiver itself.
                        const size_t receiverSlot =
                            !takesReceiver(entry.first) ||
                                    (!params.empty() && params[0].pattern && *params[0].pattern &&
                                     std::holds_alternative<ast::ThisPattern>(
                                         (*params[0].pattern)->kind))
                                ? 0
                                : 1;
                        return args.size() >= required + receiverSlot &&
                               args.size() <= params.size() + receiverSlot;
                    });
            }
            for (const auto& [funcDef, clausePtr] : orderedClauses) {
                {
                    const auto& clause = *clausePtr;
                    const bool firstParamIsThisPattern = ast::takesReceiverPattern(clause);
                    size_t requiredParams = 0;
                    for (const auto& param : clause.params) {
                        if (!param.defaultValue) {
                            requiredParams++;
                        }
                    }
                    // Between those two counts — a call that passes some of the
                    // defaulted parameters and leaves the rest out — the count
                    // cannot say whether args[0] is the receiver. A first argument
                    // the first parameter's declared type rejects can only be one.
                    const bool receiverByType = [&] {
                        if (args.size() <= requiredParams + 1 ||
                            args.size() > clause.params.size()) {
                            return false;
                        }
                        const auto* declared = dispatchParamType(clause.params[0]);
                        return declared && !runtimeTypeMatches(args[0], *declared);
                    }();
                    size_t argOffset = 0;
                    if (!firstParamIsThisPattern && takesReceiver(funcDef) && !args.empty() &&
                        (args.size() == requiredParams + 1 || args.size() > clause.params.size() ||
                         receiverByType)) {
                        argOffset = 1;
                    }
                    // See preferTypeMatched above: a fully type-matched clause
                    // somewhere in this name's definition set answers the call.
                    // Only clauses carrying NO dispatch information of their own
                    // step aside — every param a plain binder with no declared
                    // type. A clause with a pattern parameter (`let repeat(0)`)
                    // discriminates by pattern and keeps its place, or the typed
                    // sibling shadows it and `repeat(0)` runs the general
                    // clause's negative-count guard.
                    if (preferTypeMatched && funcDef != selectedDef &&
                        !selectedOverTyped(funcDef)) {
                        // One taking only the receiver, written beside the typed
                        // one, says so by its arity: `let -()` next to `let
                        // -(other: Vec)` is what `-v` calls, and stepping aside
                        // ran the binary one with `v` as `other` and no `this`.
                        // The prelude's untyped `sum` beside a block's own
                        // `sum(books: [Book])` still steps aside.
                        bool uninformative =
                            !clause.params.empty() || args.size() != 1 || !typeMatchedDef ||
                            funcDef->location.file != typeMatchedDef->location.file;
                        for (const auto& param : clause.params) {
                            if ((param.pattern && *param.pattern) || dispatchParamType(param)) {
                                uninformative = false;
                                break;
                            }
                        }
                        if (uninformative) {
                            continue;
                        }
                    }

                    std::vector<std::pair<std::string, ValuePtr>> dictionaries;
                    for (std::size_t i = 0; i < clause.params.size() && i + argOffset < args.size();
                         ++i) {
                        const auto& param = clause.params[i];
                        if (!param.name || !param.type || !*param.type) {
                            continue;
                        }
                        const auto* type = std::get_if<ast::TypeName>(&(*param.type)->kind);
                        if (!type || type->parts.empty()) {
                            continue;
                        }
                        std::string written = kex::join(type->parts, ".");
                        const auto identity = traitIdentityOf(written, m_currentModule);
                        if (!m_traitFunctions.contains(identity)) {
                            continue;
                        }
                        // Its requirements and those of every trait it builds on.
                        std::vector<std::string> functions;
                        for (const auto& held : traitWithRequired(identity)) {
                            if (const auto found = m_traitFunctions.find(held);
                                found != m_traitFunctions.end()) {
                                functions.insert(
                                    functions.end(), found->second.begin(), found->second.end());
                            }
                        }
                        for (const auto& function : functions) {
                            auto functionArgs = std::vector<ValuePtr>{args[i + argOffset]};
                            auto resolved =
                                resolveFunctionName(args[i + argOffset], function, &functionArgs);
                            auto target = m_env->get(resolved);
                            if (!target) {
                                if (auto global = m_functionValues.find(resolved);
                                    global != m_functionValues.end()) {
                                    target = global->second;
                                }
                            }
                            if (!target) {
                                const auto fallback =
                                    kex::mangle::qualify(type->parts.front(), function);
                                target = m_env->get(fallback);
                                if (!target) {
                                    if (auto global = m_functionValues.find(fallback);
                                        global != m_functionValues.end()) {
                                        target = global->second;
                                    }
                                }
                            }
                            if (!target) {
                                target = m_env->get(function);
                            }
                            if (!target) {
                                continue;
                            }
                            auto dictionary = std::make_shared<Value>();
                            dictionary->data =
                                FunctionValue{resolved, [target](std::vector<ValuePtr> callArgs) {
                                                  auto* answer =
                                                      std::get_if<FunctionValue>(&target->data);
                                                  if (!answer || !answer->native) {
                                                      return Value::none();
                                                  }
                                                  return answer->native(std::move(callArgs));
                                              }};
                            dictionaries.push_back(
                                {"__trait_dictionary__" +
                                     kex::mangle::qualify(*param.name, function),
                                 std::move(dictionary)});
                        }
                    }
                    pushEnv();
                    // An import captured before the module defined its own function
                    // of that name (a `private do` below the caller) must not shadow
                    // it: the module's definition is what `Tool.sha256` names (#103).
                    m_env->setImports(importsOf(*capturedImports));
                    for (const auto& [name, value] : dictionaries) {
                        m_env->define(name, value);
                    }
                    // A slot called by its server loop: `sender` and `self` are
                    // bound, and it leaves as (Tag, Value, New). The flag holds
                    // for every clause tried; the loop clears it after the call.
                    const std::string* slotTag = nullptr;
                    if ((funcDef->isSlot || funcDef->hook != ast::ServingHook::None) &&
                        m_slotCall) {
                        if (auto tag = m_slotTags.find(funcDef); tag != m_slotTags.end()) {
                            slotTag = &tag->second;
                        }
                        if (m_servingFrom) {
                            m_env->define("sender", m_servingFrom);
                        }
                        m_env->define(
                            "self", Value::server(
                                        m_servingSelf.value_or(m_scheduler->currentProcessId()),
                                        m_scheduler.get()));
                    }
                    const auto slotExit = [&](ValuePtr value) -> ValuePtr {
                        if (!slotTag) {
                            return value;
                        }
                        auto next = m_env->get("new");
                        return Value::tuple(
                            {Value::atom(*slotTag), std::move(value), next ? next : Value::unit()});
                    };
                    bool matched = true;

                    // UFCS: if this function is scoped to a type (its name carries a scope),
                    // the first arg is always "this" (the receiver). Fall back to the old
                    // args.size() > params heuristic for free functions that might receive
                    // extra args through some other path.
                    // Decide whether args[0] is the implicit receiver ("this") or
                    // an explicit first-param match.
                    //
                    // Rules:
                    // 1. If the first param is a ThisPattern (@Pat), it explicitly
                    //    matches the receiver — argOffset stays 0.
                    // 2. If args has one MORE element than the (non-default) params
                    //    and this is a type-scoped function, the extra arg is the
                    //    receiver — argOffset = 1. This handles `from(table)` called
                    //    as `q.from(:users)` (args=[q,:users], params=[table]).
                    // 3. Legacy: any extra arg beyond params is the receiver (the
                    //    old `args.size() > clause.params.size()` check). Handles
                    //    pre-@ make-block functions like `let pub(b) = b.priv`.
                    if (firstParamIsThisPattern) {
                        // @Pat: receiver is pattern-matched as first param; bind this for @field access
                        if (!args.empty()) {
                            m_env->define("this", args[0]);
                            m_env->define("new", args[0], /*isMutable=*/true);
                        }
                    } else if (
                        takesReceiver(funcDef) && !args.empty() &&
                        args.size() == requiredParams + 1) {
                        // Type-scoped function called with exactly required-params + 1 args:
                        // the extra arg is the receiver.
                        m_env->define("this", args[0]);
                        m_env->define("new", args[0], /*isMutable=*/true);
                    } else if (
                        takesReceiver(funcDef) &&
                        (args.size() > clause.params.size() || receiverByType)) {
                        // Legacy fallback: more args than declared params → first is receiver.
                        m_env->define("this", args[0]);
                        m_env->define("new", args[0], /*isMutable=*/true);
                    } else if (
                        takesReceiver(funcDef) && argOffset == 0 && !args.empty() &&
                        (ast::takesReceiverPattern(clause) || receiverByPattern(funcDef))) {
                        // A receiver matched by its shape (`let handle({ routes },
                        // request)`) is still `this` in the body, as `@Pat` is. So is
                        // a later clause's first parameter, whatever it is (`_`), once
                        // the first clause takes the receiver so: lowering decides it
                        // for the whole function (lowerMake, kexhq/kex#1135).
                        m_env->define("this", args[0]);
                        m_env->define("new", args[0], /*isMutable=*/true);
                    }

                    for (size_t i = 0; i < clause.params.size(); i++) {
                        const auto& param = clause.params[i];
                        const bool omittedDefault =
                            param.defaultValue && i + argOffset < args.size() &&
                            std::holds_alternative<AtomValue>(args[i + argOffset]->data) &&
                            std::get<AtomValue>(args[i + argOffset]->data).name ==
                                "__kex_default_argument__";
                        if ((i + argOffset) < args.size() && !omittedDefault) {
                            const auto* dispatchType = dispatchParamType(param);
                            // The checker passed only what implements a trait.
                            if (dispatchByParamType && dispatchType &&
                                !runtimeTypeMatches(args[i + argOffset], *dispatchType) &&
                                !m_programs.takesTrait(param)) {
                                matched = false;
                                break;
                            }
                            if (param.pattern && *param.pattern) {
                                if (!matchPattern(**param.pattern, args[i + argOffset])) {
                                    matched = false;
                                    break;
                                }
                            } else if (param.name.has_value()) {
                                m_env->define(*param.name, args[i + argOffset]);
                            }
                        } else if (param.defaultValue && *param.defaultValue) {
                            // No arg provided — use the default value
                            if (param.name.has_value()) {
                                m_env->define(*param.name, eval(**param.defaultValue));
                            }
                        } else {
                            matched = false;
                            break;
                        }
                    }

                    // Reject a clause that can't consume all the (post-receiver)
                    // args, so a lower-arity overload doesn't silently drop them
                    // (e.g. `sort/1`/`count/1` swallowing `.sort(cmp)`/`.count(pred)`
                    // instead of dispatching to the /2 form). Missing arguments
                    // are accepted only when their parameters have defaults.
                    if (matched && args.size() > argOffset + clause.params.size()) {
                        matched = false;
                    }

                    if (matched) {
                        auto collectionBlock = [&](const ast::TypeExpr* type) {
                            std::function<bool(const ast::TypeExpr*)> check =
                                [&](const ast::TypeExpr* current) -> bool {
                                if (!current) {
                                    return false;
                                }
                                if (const auto* block =
                                        std::get_if<ast::BlockType>(&current->kind)) {
                                    return block->inner && std::holds_alternative<ast::ListType>(
                                                               block->inner->kind);
                                }
                                if (const auto* name = std::get_if<ast::TypeName>(&current->kind);
                                    name && name->parts.size() == 1) {
                                    auto alias = m_typeAliases.find(name->parts.front());
                                    return alias != m_typeAliases.end() && check(alias->second);
                                }
                                return false;
                            };
                            return check(type);
                        };
                        const RuntimeSignature* runtimeSignature = nullptr;
                        if (auto found = m_runtimeSignatures.find(regName);
                            found != m_runtimeSignatures.end()) {
                            for (const auto& signature : found->second) {
                                if (signature.params.size() == clause.params.size()) {
                                    runtimeSignature = &signature;
                                    break;
                                }
                            }
                        }
                        struct CollectionGuard {
                            std::vector<std::shared_ptr<int>> depths;
                            ~CollectionGuard() {
                                for (const auto& depth : depths) {
                                    --*depth;
                                }
                            }
                        } collectionGuard;
                        for (size_t i = 0; i < clause.params.size() && i + argOffset < args.size();
                             ++i) {
                            const ast::TypeExpr* type =
                                clause.params[i].type && *clause.params[i].type
                                    ? clause.params[i].type->get()
                                : runtimeSignature && i < runtimeSignature->params.size()
                                    ? runtimeSignature->params[i]
                                    : nullptr;
                            if (!collectionBlock(type)) {
                                continue;
                            }
                            auto* function = std::get_if<FunctionValue>(&args[i + argOffset]->data);
                            if (!function || !function->collectionDepth) {
                                continue;
                            }
                            ++*function->collectionDepth;
                            collectionGuard.depths.push_back(function->collectionDepth);
                        }
                        // catch(...) (not just ReturnException) so a RuntimeError
                        // — e.g. a failed `assert` caught higher up by `it` — still
                        // pops this scope before propagating; otherwise m_env
                        // leaks one level deep for the rest of the program (see
                        // the identical guard on the MatchExpr clause loop above).
                        auto returnFrame = std::make_shared<bool>(true);
                        m_env->setReturnFrame(returnFrame);
                        struct FrameGuard {
                            std::shared_ptr<bool> frame;
                            ~FrameGuard() {
                                *frame = false;
                            }
                        } frameGuard{returnFrame};
                        const auto bodyScope = faultScope();
                        // The frame this call pushed, if any, is the one its
                        // body's letters read (m_visibleTypeFrames).
                        struct VisibleTypes {
                            std::size_t& visible;
                            std::size_t outer;
                            ~VisibleTypes() {
                                visible = outer;
                            }
                        } visibleTypes{
                            m_visibleTypeFrames,
                            std::exchange(m_visibleTypeFrames, m_typeFrames.size())};
                        auto rescueWith = [&](const ValuePtr& reason) -> ValuePtr {
                            try {
                                auto result = evalRescue(*clause.rescue, reason, funcDef->location);
                                popEnv();
                                return result;
                            } catch (ReturnException& ret) {
                                popEnv();
                                if (!ret.targets(returnFrame)) {
                                    throw;
                                }
                                return ret.value();
                            }
                        };
                        try {
                            auto result = evalBody(clause.body);
                            result = slotExit(std::move(result));
                            popEnv();
                            return result;
                        } catch (const ProgramError& fault) {
                            // A runtime fault: rescued by the function's own
                            // `rescue`, and otherwise passed on to its caller.
                            if (!clause.rescue || !rescuableFault(fault)) {
                                popEnv();
                                throw;
                            }
                            return rescueWith(rescuedFault(fault, bodyScope));
                        } catch (TryException& e) {
                            if (clause.rescue) {
                                return rescueWith(e.error());
                            }
                            popEnv();
                            if (clause.isCompileTime) {
                                throw ConstantFailure(
                                    regName, e.error()->toString(), clause.body.front()->location);
                            }
                            // No rescue — this call's result IS Error(e). Return
                            // it; throwing a ReturnException here would escape
                            // THIS frame (a throw inside a catch handler skips
                            // that try's sibling handlers) and be caught by the
                            // caller instead — which silently ended `main` when a
                            // `.try` failure propagated out of a nested call.
                            return tryFailureResult(e.error());
                        } catch (ReturnException& ret) {
                            // A block's `return` for some other call — the one it
                            // was written in — passes through this one.
                            if (!ret.targets(returnFrame)) {
                                popEnv();
                                throw;
                            }
                            auto result = slotExit(ret.value());
                            popEnv();
                            return result;
                        } catch (const BreakException&) {
                            popEnv();
                            throw RuntimeError("'break' used outside a loop", funcDef->location);
                        } catch (const NextException&) {
                            popEnv();
                            throw RuntimeError("'next' used outside a loop", funcDef->location);
                        } catch (...) {
                            popEnv();
                            throw;
                        }
                    }

                    popEnv();
                }
            }

            // A module body has no separate "bare value" construct the way a
            // FILE's own top level does (the synthetic-main collection IR
            // lowering gives a top-level `let NAME = expr`) — so `let greet =
            // do |x| ... end` inside `module M do ... end` registers here too,
            // as an ordinary zero-param FunctionDef, purely because that is the
            // only top-level-declaration machinery a module body has. Called
            // with MORE args than its own zero, those args were never meant for
            // THIS registration (the arity-reject check above correctly ruled
            // every real clause out) — they are meant for whatever VALUE this
            // binding evaluates to, exactly as the identical file-top-level
            // spelling already works: `let greet = do |x| ... end; greet("Ada")`
            // at a file's own top level resolves "greet" to the closure value
            // directly and applies it, never routing through this dispatch at
            // all. A single zero-param clause is that same shape; evaluate it
            // for its value and apply the supplied args to THAT, instead of
            // falling through to the generic "nothing matched" `None` below
            // (kexhq/rodolfo's docs/kex-issues.md's follow-up on kexhq/kex#385:
            // `Module.name(args)` on such a binding silently returned `""` —
            // Optional.None's own showable rendering — with no error at all).
            if (!args.empty() && m_functionDefs.count(regName) &&
                m_functionDefs.at(regName).size() == 1) {
                const auto* onlyDef = m_functionDefs.at(regName).front();
                if (onlyDef->clauses.size() == 1 && onlyDef->clauses.front().params.empty()) {
                    pushEnv();
                    m_env->setImports(importsOf(*capturedImports));
                    ValuePtr bound;
                    // A function body like any other: a block's `return` in it
                    // leaves it.
                    auto bindingFrame = std::make_shared<bool>(true);
                    m_env->setReturnFrame(bindingFrame);
                    try {
                        bound = evalBody(onlyDef->clauses.front().body);
                    } catch (ReturnException& ret) {
                        *bindingFrame = false;
                        if (!ret.targets(bindingFrame)) {
                            popEnv();
                            throw;
                        }
                        bound = ret.value();
                    } catch (...) {
                        *bindingFrame = false;
                        popEnv();
                        throw;
                    }
                    *bindingFrame = false;
                    popEnv();
                    if (auto* boundFunc = std::get_if<FunctionValue>(&bound->data);
                        boundFunc && boundFunc->native) {
                        return boundFunc->native(std::move(args));
                    }
                }
            }

            // A free function overloaded by declared type that no overload of
            // takes these arguments: a missing clause, as on BEAM. `None` was
            // answered instead, and `describe(2.5)` printed an empty line
            // (kexhq/kex#643). A `make` function keeps the `None`: a `to` that
            // no conversion answers is an empty Optional.
            // A free function no clause of which takes this many arguments is
            // a wrong call, not a missing value: the checker reports it as
            // KEXET-0472, and a `compiled` block, which runs here before the
            // checker sees it, turned it into `None` (kexhq/kex#1570).
            if (!anyTakesReceiver) {
                const auto takesCount = [&](const auto& entry) {
                    const auto& params = entry.second->params;
                    const auto required = static_cast<std::size_t>(std::ranges::count_if(
                        params, [](const auto& param) { return !param.defaultValue; }));
                    return args.size() >= required && args.size() <= params.size();
                };
                if (!orderedClauses.empty() && std::ranges::none_of(orderedClauses, takesCount)) {
                    throw RuntimeError(
                        "`" + regName + "` expects " +
                            std::to_string(orderedClauses.front().second->params.size()) +
                            " argument(s), got " + std::to_string(args.size()),
                        m_lastCallLocation);
                }
            }
            if (dispatchByParamType && !isFunction) {
                std::string shown;
                for (const auto& arg : args) {
                    shown +=
                        (shown.empty() ? "" : ", ") + (arg ? arg->inspect() : std::string("?"));
                }
                throw RuntimeError(
                    "no matching clause for " + regName + "(" + shown + ")", m_lastCallLocation);
            }
            return Value::none();
        }};
    std::get<FunctionValue>(funcValue->data).definition = regName;

    m_env->define(regName, funcValue);
    m_functionValues[regName] = funcValue;
}

auto Evaluator::execMakeDef(const ast::MakeDef& def, const std::string& enclosingModule) -> void {
    // A union target (`make Float | Integer`) applies the block to every
    // member, so registration runs once per name. A block with no nameable
    // target still runs once with an empty name, as it always has.
    auto targetNames =
        kex::makeTargetNames(def.target, enclosingModule, m_moduleDeclaredRecords[enclosingModule]);
    // A type another module declares, named bare through a `using` (`make
    // Date` under `using Date`), is that module's type, as the checker
    // decided. Read as written, the block extended a `Date` no value has,
    // and `date.to(String, culture: hu)` found no such clause. The name as
    // written stays too: a type declared in a module of its own name and
    // aliased beside it (`make MessageError` for `MessageError.MessageError`) has
    // values that carry the short name. A transparent alias is the type it
    // stands for: `make Name` (`type Name = String`) extends String, the type
    // a value of it has, which a block kept under `Name` alone never reached.
    const auto* decided = m_programs.makeTargetsOf(def);
    if (decided && decided->size() > targetNames.size()) {
        // `make Place` (`type Place = String | Local`) is for each member.
        targetNames.insert(targetNames.end(), decided->begin(), decided->end());
    } else if (decided && decided->size() == targetNames.size()) {
        const auto written = targetNames.size();
        for (size_t i = 0; i < written; ++i) {
            const auto& identity = (*decided)[i];
            if (identity == targetNames[i]) {
                continue;
            }
            const bool qualified = identity.ends_with("." + targetNames[i]);
            // `make Type<Point>` is for that one type value, not for every one.
            if (targetNames[i] == kex::names::kTypeRecord && !qualified) {
                targetNames[i] = identity;
                continue;
            }
            if (!qualified || enclosingModule.empty() ||
                !identity.starts_with(enclosingModule + ".")) {
                targetNames.push_back(identity);
            }
        }
    }
    // A sum type of the module, whose values carry its identity.
    for (size_t i = 0, written = targetNames.size(); i < written; ++i) {
        const auto identity = kex::mangle::qualify(enclosingModule, targetNames[i]);
        if (m_adtVariants.count(identity) &&
            std::ranges::find(targetNames, identity) == targetNames.end()) {
            targetNames.push_back(identity);
        }
    }
    if (targetNames.empty()) {
        targetNames.push_back("");
    }
    for (const auto& typeName : targetNames) {
        execMakeDefFor(def, typeName, enclosingModule);
    }
}

auto Evaluator::execMakeDefFor(
    const ast::MakeDef& def, const std::string& typeName, const std::string& enclosingModule)
    -> void {

    // A function's call arity: AST param count, +1 for the implicit `this` unless
    // the first param IS the receiver (an `@`/record/range pattern). So
    // `count(@[])` is arity 1 but `count(pred)` is arity 2 — a type may define
    // both, and a trait default for one must NOT be blocked by the other.
    auto arityOf = [](const ast::FunctionDef* fd) -> size_t {
        if (!fd || fd->clauses.empty()) {
            return 1;
        }
        return ast::makeFunctionArity(fd->clauses[0]);
    };

    // Collect the make block's own functions keyed by (name, arity).
    std::set<std::pair<std::string, size_t>> ownFunctions;
    auto addOwn = [&](const ast::FunctionDef* fd) {
        if (fd) {
            ownFunctions.insert({fd->name, arityOf(fd)});
        }
    };
    for (const auto& item : def.body) {
        if (auto* fn = std::get_if<std::unique_ptr<ast::FunctionDef>>(&item)) {
            addOwn(fn->get());
        } else if (auto* vb = std::get_if<std::unique_ptr<ast::VisibilityBlock>>(&item)) {
            if (*vb) {
                for (const auto& vi : (*vb)->items) {
                    if (auto* vf = std::get_if<std::unique_ptr<ast::FunctionDef>>(&vi)) {
                        addOwn(vf->get());
                    }
                }
            }
        }
    }

    if (def.isServing) {
        auto noteSlot = [&](const ast::FunctionDef* fd) {
            if (fd && fd->hook != ast::ServingHook::None) {
                m_slotTags[fd] = "kex_hook";
                m_servingHooks[typeName][fd->name] = fd;
                return;
            }
            if (!fd || !fd->isSlot) {
                return;
            }
            m_slotNames.insert(fd->name);
            if (fd->isAsync) {
                m_castSlots.insert(fd->name);
            }
            switch (ast::slotKind(*fd, ast::slotDeclaration(def, fd->name))) {
                case ast::SlotKind::Answer: m_slotTags[fd] = "kex_slot"; break;
                case ast::SlotKind::Reply: m_slotTags[fd] = "kex_reply"; break;
                case ast::SlotKind::Async: m_slotTags[fd] = "kex_async"; break;
                case ast::SlotKind::AsyncStop: m_slotTags[fd] = "kex_async_stop"; break;
            }
        };
        for (const auto& item : def.body) {
            if (auto* fn = std::get_if<std::unique_ptr<ast::FunctionDef>>(&item)) {
                noteSlot(fn->get());
            } else if (auto* block = std::get_if<std::unique_ptr<ast::VisibilityBlock>>(&item);
                       block && *block) {
                for (const auto& inner : (*block)->items) {
                    if (auto* fn = std::get_if<std::unique_ptr<ast::FunctionDef>>(&inner)) {
                        noteSlot(fn->get());
                    }
                }
            }
        }
    }

    // Process the make block's own functions.
    for (const auto& item : def.body) {
        std::visit(
            [this, &typeName, &enclosingModule](const auto& node) {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, std::unique_ptr<ast::FunctionDef>>) {
                    m_makeModules[node.get()] = {enclosingModule, false};
                    execFunctionDef(*node, typeName, true, enclosingModule);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::VisibilityBlock>>) {
                    execVisibilityBlock(*node, typeName, true, enclosingModule);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::TypeAnnotation>>) {
                    registerRuntimeSignature(*node, typeName, true);
                }
            },
            item);
    }

    // Inherit default functions from implemented traits: those the checker
    // decided this block inherits (a type's own function in any of its blocks
    // beats a default), the same ones lowering splices in.
    if (const auto* inherited = m_programs.inheritedDefaultsOf(def)) {
        // Each default's clauses, where the trait registered them (the
        // prelude's traits included), collected before any is defined:
        // defining inserts into m_functionDefs.
        std::vector<const ast::FunctionDef*> bodies;
        for (const auto& [trait, defaultName] : *inherited) {
            if (const auto found =
                    m_functionDefs.find(trait + std::string(kex::mangle::kSeparator) + defaultName);
                found != m_functionDefs.end()) {
                for (const auto* function : found->second) {
                    if (function && !function->clauses.empty() &&
                        !function->clauses[0].body.empty()) {
                        bodies.push_back(function);
                    }
                }
            }
        }
        for (const auto* function : bodies) {
            execFunctionDef(*function, typeName, true);
        }
        return;
    }
    // Unchecked (`--no-check`): no checker answers, so the block's own
    // functions alone decide. Each trait claimed, and each one they build on.
    std::vector<std::string> claimedTraits;
    for (const auto& written : def.implements) {
        const auto traitName = traitIdentityOf(written, enclosingModule, true);
        if (traitName.empty()) {
            continue;
        }
        for (const auto& trait : traitWithRequired(traitName)) {
            if (std::find(claimedTraits.begin(), claimedTraits.end(), trait) ==
                claimedTraits.end()) {
                claimedTraits.push_back(trait);
            }
        }
    }
    for (const auto& traitName : claimedTraits) {
        std::string prefix = traitName + std::string(kex::mangle::kSeparator);
        std::vector<const ast::FunctionDef*> inheritedFunctions;
        for (const auto& [key, fns] : m_functionDefs) {
            if (key.rfind(prefix, 0) != 0) {
                continue; // doesn't start with prefix
            }
            for (const auto* traitFn : fns) {
                if (!traitFn) {
                    continue;
                }
                if (traitFn->clauses.empty() || traitFn->clauses[0].body.empty()) {
                    continue;
                }
                if (ownFunctions.count({traitFn->name, arityOf(traitFn)})) {
                    continue;
                }
                inheritedFunctions.push_back(traitFn);
            }
        }
        // execFunctionDef inserts into m_functionDefs. Do that only after
        // traversal: inserting while iterating an unordered_map can rehash it,
        // invalidating the iterator and silently dropping later trait functions.
        for (const auto* traitFn : inheritedFunctions) {
            execFunctionDef(*traitFn, typeName, true);
        }
    }
}

auto Evaluator::execMainBlock(const ast::MainBlock& block) -> ValuePtr {
    if (!m_replMode && !block.synthetic) {
        pushEnv();
    }
    // main(args) or main(args, env) — bind script arguments and optionally
    // the ENV snapshot (Map<String, String>) to the declared parameters.
    if (!block.params.empty()) {
        std::vector<ValuePtr> elems;
        for (const auto& arg : m_scriptArgs) {
            elems.push_back(Value::string(arg));
        }
        auto argsValue = Value::list(std::move(elems));
        const auto& param = block.params[0];
        if (param.pattern && *param.pattern) {
            matchPattern(**param.pattern, argsValue);
        } else if (param.name) {
            m_env->define(*param.name, argsValue);
        }
        if (block.params.size() >= 2) {
            // The environment as `main` starts, a Map as BEAM passes it
            // (kex_io:env_map/0): binding the ENV capability itself let a
            // later ENV.set show through the parameter (kexhq/kex#853).
            // rebuildEnvMap replaces m_envMap rather than changing it, so
            // holding it is holding a snapshot.
            auto envValue = m_envMap;
            if (!envValue) {
                envValue = std::make_shared<Value>();
                envValue->data = MapValue{};
            }
            const auto& envParam = block.params[1];
            if (envParam.name) {
                m_env->define(*envParam.name, envValue);
            }
        }
    }
    ValuePtr result;
    // `main` is a function a block can return from, as on BEAM.
    auto mainFrame = std::make_shared<bool>(true);
    m_env->setReturnFrame(mainFrame);
    struct FrameGuard {
        std::shared_ptr<bool> frame;
        ~FrameGuard() {
            *frame = false;
        }
    } frameGuard{mainFrame};
    const auto bodyScope = faultScope();
    try {
        result = evalBody(block.body);
    } catch (const ProgramError& fault) {
        if (!block.rescue || !rescuableFault(fault)) {
            throw;
        }
        try {
            result = evalRescue(*block.rescue, rescuedFault(fault, bodyScope), block.location);
        } catch (ReturnException& ret) {
            result = ret.value();
        }
    } catch (TryException& e) {
        if (block.rescue) {
            try {
                result = evalRescue(*block.rescue, e.error(), block.location);
            } catch (ReturnException& ret) {
                result = ret.value();
            }
        } else {
            if (!m_replMode && !block.synthetic) {
                popEnv();
            }
            throw RuntimeError(
                ".try failed with no rescue handler: " + e.error()->toString(), block.location);
        }
    } catch (ReturnException& ret) {
        result = ret.value();
    } catch (const BreakException&) {
        if (!m_replMode && !block.synthetic) {
            popEnv();
        }
        throw RuntimeError("'break' used outside a loop", block.location);
    } catch (const NextException&) {
        if (!m_replMode && !block.synthetic) {
            popEnv();
        }
        throw RuntimeError("'next' used outside a loop", block.location);
    }
    if (!m_replMode && !block.synthetic) {
        popEnv();
    }
    return result;
}

// `x.as(T)`, as the checker decided it (`Conversion`, `target` the type):
// distinct conversions are representation-erased, the retag proved valid by
// the check, so the value is unchanged. String is the one non-erased total
// conversion, the same universal display representation as `to(String)`.
// The module function whose signature the checker selected for `call`, as
// the walker binds it, unless its module is a capability a `with` replaced
// here (the replacement answers, on the run-time path). "" otherwise.
auto Evaluator::decidedModuleFunction(const ast::Expr& expr, const ast::DotCall& call) const
    -> std::string {
    if (const auto* selected = m_programs.selectedSignatureOf(expr);
        selected && !selected->declaringModule.empty() &&
        !replacedCapability(selected->declaringModule, call.name)) {
        if (auto qualified = kex::mangle::qualify(selected->declaringModule, call.name);
            m_functionDefs.count(qualified)) {
            return qualified;
        }
    }
    return {};
}

// The function the checker decided a dot call reaches, as the walker binds
// it: the receiver type's own function for `MakeFunction`, else the module function
// whose signature it selected (a label such as `in:` reaching the clause that
// declares it), unless that module is a capability a `with` replaced here:
// the replacement answers, on the run-time path, as lowering's
// capabilityDispatchLowered asks the context first. "" when the value decides.
auto Evaluator::forgetFunctions(const ast::Program& program) -> void {
    std::unordered_set<const ast::FunctionDef*> forgotten;
    const auto collect = [&](const auto& self, const auto& items) -> void {
        for (const auto& item : items) {
            std::visit(
                [&](const auto& node) {
                    using T = std::decay_t<decltype(node)>;
                    if constexpr (std::is_same_v<T, std::unique_ptr<ast::FunctionDef>>) {
                        forgotten.insert(node.get());
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::ModuleDef>>) {
                        self(self, node->body);
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::VisibilityBlock>>) {
                        self(self, node->items);
                    }
                },
                item);
        }
    };
    collect(collect, program.items);
    for (auto& [name, defs] : m_functionDefs) {
        const auto dropped = std::erase_if(
            defs, [&](const ast::FunctionDef* def) { return forgotten.contains(def); });
        if (dropped > 0 && defs.empty()) {
            m_functionValues.erase(name);
            m_env->erase(name);
        }
    }
}

auto Evaluator::selectOverload(const ast::Expr& call) -> OverloadScope {
    const auto* selected = m_programs.empty() ? nullptr : m_programs.selectedSignatureOf(call);
    SelectedCall made;
    if (selected) {
        made.signature = selected;
        if (const auto* dotCall = std::get_if<ast::DotCall>(&call.kind)) {
            made.name = &dotCall->name;
        } else if (const auto* function = std::get_if<ast::FunctionCall>(&call.kind)) {
            made.name = &function->name;
        }
    }
    return OverloadScope{*this, selected ? selected->clause : nullptr, made};
}

auto Evaluator::clauseTakesTrait(const ast::FunctionClause& clause) -> bool {
    const auto [known, added] = m_clauseTakesTrait.emplace(&clause, false);
    if (added) {
        known->second = std::ranges::any_of(
            clause.params, [&](const ast::Param& param) { return m_programs.takesTrait(param); });
    }

    return known->second;
}

auto Evaluator::importedBinding(const ast::Expr& written, const std::string& name) const
    -> ValuePtr {
    for (auto scope = m_currentModule; !scope.empty(); scope = kex::mangle::scopeOf(scope)) {
        if (auto found = m_env->get(kex::mangle::qualify(scope, name))) {
            return found;
        }
    }
    // The program's own top-level `using`s: a loaded module does not see them.
    const bool imported = m_mainProgram && m_programs.ownerOf(written) == m_mainProgram &&
                          std::ranges::any_of(m_importScopes, [&](const auto& scope) {
                              return scope.contains(name);
                          });

    return imported ? m_env->get(name) : nullptr;
}

auto Evaluator::importedConstructor(const ast::Expr& written, const std::string& name) const
    -> ValuePtr {
    // Collapse carries a name it cannot tell from a binding of the running
    // program through as it is written.
    if (auto bound = m_env->get(name);
        bound && std::holds_alternative<PlaceholderValue>(bound->data)) {
        return bound;
    }
    auto found = importedBinding(written, name);

    return found && std::holds_alternative<VariantValue>(found->data) ? found : nullptr;
}

auto Evaluator::importedRecord(const ast::Expr& written, const std::string& name) const
    -> std::string {
    const auto found = importedBinding(written, name);
    const auto* token = found ? std::get_if<RecordValue>(&found->data) : nullptr;

    return token && m_recordDefs.count(token->typeName) ? token->typeName : std::string{};
}

auto Evaluator::liftNumber(const ValuePtr& number, const ValuePtr& like) -> ValuePtr {
    const std::vector<ValuePtr> args{like, number};
    const auto lift = resolveFunctionName(like, names::kFromNumberFunction, &args);

    return lift == names::kFromNumberFunction ? nullptr : callFunction(lift, args, {}, {});
}

auto Evaluator::declaredTypeName(const ValuePtr& value) const -> std::string {
    if (const auto* record = std::get_if<RecordValue>(&value->data)) {
        return record->typeName;
    }
    const auto* variant = std::get_if<VariantValue>(&value->data);
    if (!variant || !variant->parentType.empty()) {
        return variant ? variant->parentType : std::string{};
    }
    const auto parent = m_variantParent.find(variant->tag);
    return parent == m_variantParent.end() ? std::string{} : parent->second;
}

auto Evaluator::isVariantOf(const ValuePtr& value, const std::string& type) const -> bool {
    const auto* variant = std::get_if<VariantValue>(&value->data);
    if (!variant) {
        return false;
    }
    if (variant->parentType == type) {
        return true;
    }
    // A native function may name the type otherwise than its declaration
    // (Kex.AST's nodes): then by the constructor.
    const auto parent = m_variantParent.find(variant->tag);
    return parent != m_variantParent.end() && parent->second == type;
}

auto Evaluator::declaredCompare(const ValuePtr& a, const ValuePtr& b) const -> std::string {
    const auto type = declaredTypeName(a);
    // `Number.compare` is the built-in Number's, also for a `record Number`:
    // the checker refuses a second one under that name.
    if (type.empty() || type != declaredTypeName(b) || type == names::kOrderingType ||
        semantic::isPrimitiveTypeName(type)) {
        return {};
    }
    const std::vector<ValuePtr> args{a, b};
    const auto compare = resolveFunctionName(a, names::kCompareFunction, &args);

    return compare == names::kCompareFunction ? std::string{} : compare;
}

auto Evaluator::declaredEqual(const ValuePtr& a, const ValuePtr& b) -> std::optional<bool> {
    const std::vector<ValuePtr> args{a, b};
    const auto compare = declaredCompare(a, b);
    if (compare.empty()) {
        return std::nullopt;
    }
    const auto answer = callFunction(compare, args, {}, {});
    const auto* ordering = std::get_if<VariantValue>(&answer->data);
    if (!ordering) {
        return std::nullopt;
    }

    return ordering->tag == names::kOrderingEqual;
}

auto Evaluator::equalityHooks() -> EqualityHooks {
    return {
        [this](const ValuePtr& number, const ValuePtr& like) { return liftNumber(number, like); },
        [this](const ValuePtr& a, const ValuePtr& b) { return declaredEqual(a, b); },
    };
}

auto Evaluator::decidedFunction(const ast::Expr& expr, const ast::DotCall& call) const
    -> std::string {
    if (const auto& decided = m_programs.targetOf(call);
        decided.kind == hir::TargetKind::MakeFunction) {
        return ownFunctionName(decided.owner, call.name);
    }
    // An imported make-block function the checker proved this receiver's type
    // runs: that type's own, before a same-named free function a `using`
    // brought in, which the value-decided lookup below finds first.
    if (const auto& decided = m_programs.targetOf(call);
        decided.kind == hir::TargetKind::Imported && !decided.receiverHead.empty()) {
        if (auto own = ownFunctionName(decided.receiverHead, call.name); !own.empty()) {
            return own;
        }
    }
    if (auto module = decidedModuleFunction(expr, call); !module.empty()) {
        return module;
    }
    // A receiver function the checker chose by the receiver's type (the
    // prelude's `List.map` for a list): that type's implementation, when it
    // has one at this call's arity. A Map's `count(pred)` is declared on Map
    // but its body is Enumerable's, while `Map.count` is the zero-argument one:
    // the value decides that call, as BEAM's dispatcher does.
    if (const auto owner = m_programs.receiverTypeOf(expr); !owner.empty()) {
        const auto name = ownFunctionName(owner, call.name);
        const auto given = call.args.size() + call.namedArgs.size() + (call.block ? 1 : 0);
        const auto defs = m_functionDefs.find(name);
        const bool atThisArity =
            defs == m_functionDefs.end() ||
            std::any_of(defs->second.begin(), defs->second.end(), [&](const ast::FunctionDef* def) {
                return std::any_of(
                    def->clauses.begin(), def->clauses.end(), [&](const ast::FunctionClause& c) {
                        std::size_t required = c.params.size();
                        while (required > 0 && c.params[required - 1].defaultValue) {
                            --required;
                        }
                        return given >= required && given <= c.params.size();
                    });
            });
        return atThisArity ? name : std::string{};
    }
    return {};
}

// The function a labelled dot call reaches: the one the walker defined
// from the clause the checker selected, of a union `make` target's names the
// receiver's type's. A signature read from an interface (an opt-in stdlib
// module's) names no clause; then the receiver type's, or a supertype's,
// function with a clause declaring the labels. "" when neither answers.
auto Evaluator::labelledFunctionOwner(
    const ast::Expr& expr,
    const std::string& function,
    const std::vector<ValuePtr>& args,
    const NamedArgs& namedArgs) const -> std::string {
    const auto receiverType = args.empty() ? std::string{} : dispatchTypeName(args.front());
    if (const auto* selected = m_programs.selectedSignatureOf(expr); selected && selected->clause) {
        if (const auto owners = m_clauseOwners.find(selected->clause);
            owners != m_clauseOwners.end() && !owners->second.empty()) {
            for (const auto& owner : owners->second) {
                if (kex::mangle::hasScope(owner) && kex::mangle::scopeOf(owner) == receiverType) {
                    return owner;
                }
            }
            return owners->second.front();
        }
    }
    if (receiverType.empty()) {
        return {};
    }
    auto types = dispatchSupertypes(receiverType);
    types.insert(types.begin(), receiverType);
    for (const auto& type : types) {
        const auto candidate = kex::mangle::qualify(type, function);
        if (m_functionDefs.count(candidate) &&
            findNamedClause(candidate, namedArgs, args.size() - 1)) {
            return candidate;
        }
    }
    return {};
}

auto Evaluator::evalConversion(const ast::Expr& receiver, const std::string& target) -> ValuePtr {
    auto value = eval(receiver);
    // A value only the running program has stays unknown: the conversion
    // goes back around it when the result is reified.
    if (const auto* placeholder = std::get_if<PlaceholderValue>(&value->data)) {
        auto retagged = std::make_shared<Value>();
        auto copy = *placeholder;
        copy.retags.push_back(target);
        retagged->data = std::move(copy);
        return retagged;
    }
    if (target == "String") {
        return Value::string(value->toString());
    }
    // `"hello".as(Atom)`: the checker admits only a literal.
    if (target == "Atom") {
        if (const auto* text = std::get_if<StringValue>(&value->data)) {
            return Value::atom(text->value);
        }
    }
    // `(1, 2).as(List)`: the checker admits only a tuple literal.
    if (target == kex::names::kListType) {
        if (const auto* tuple = std::get_if<TupleValue>(&value->data)) {
            return Value::list(tuple->elements);
        }
    }
    return value;
}

// A runtime primitive the checker decided by its path (`Builtin`, `path`
// `Kex.Intrinsic.List.reverse`): the native builtin of that category. The
// natives live in m_intrinsicEnv, the prelude's typed wrappers in
// m_globalEnv; the category-qualified identity is authoritative, so no bare
// name leaks across categories.
auto Evaluator::evalIntrinsicCall(
    const ast::DotCall& call, const std::string& path, const SourceLocation& location) -> ValuePtr {
    std::vector<ValuePtr> args;
    for (const auto& arg : call.args) {
        args.push_back(arg ? eval(*arg) : Value::none());
    }
    if (call.block) {
        args.push_back(eval(**call.block));
    }
    const auto scope = kex::mangle::scopeOf(path);
    const auto category = scope.substr(scope.rfind('.') + 1);
    const auto native = m_intrinsicEnv->get(kex::mangle::qualify(category, call.name));
    if (!native) {
        // One this build does not define (#856): an ordinary runtime error
        // that names it.
        throw RuntimeError(
            category + "." + call.name + " is not supported on " +
                std::string(names::kWalkerSpokenName) + "; see kex --features",
            location);
    }
    if (auto* function = std::get_if<FunctionValue>(&native->data)) {
        return function->native(std::move(args));
    }
    throw RuntimeError("intrinsic " + call.name + " is not a function", location);
}

auto Evaluator::testBuiltinCalled(const ast::FunctionCall& call) const
    -> std::optional<names::TestBuiltin> {
    const auto& target = m_programs.targetOf(call);
    if (target.kind != hir::TargetKind::Builtin) {
        return std::nullopt;
    }
    return names::testBuiltinOf(target.owner);
}

// The natives are handed only their arguments; `it` needs the call site to
// tell an editor where the case is (kexhq/kex#199). Inside an `it` body the
// last `assert` is remembered too, so a failure is reported at a line an
// editor can decorate: the assert, rather than the comparison inside it, and
// exactly what the BEAM side reports (kex_test:assert_at/2,3). Whether the one
// that failed belongs to the SPEC FILE is decided when the case ends (the `it`
// builtin), as kex_test:failure_location/1 decides it on BEAM.
auto Evaluator::evalTestBuiltin(
    names::TestBuiltin builtin, const ast::FunctionCall& call, const SourceLocation& location)
    -> ValuePtr {
    if (location.line > 0) {
        m_lastCallLocation = location;
        if (builtin == names::TestBuiltin::Assert && m_inTestCase) {
            m_lastTestFileLocation = location;
        }
    }
    std::vector<ValuePtr> args;
    for (const auto& arg : call.args) {
        args.push_back(arg ? eval(*arg) : Value::none());
    }
    if (call.block) {
        args.push_back(eval(**call.block));
    }
    const auto name = std::string(names::testBuiltinName(builtin));
    const auto native = m_intrinsicEnv->get(kex::mangle::qualify("Test", name));
    auto* function = native ? std::get_if<FunctionValue>(&native->data) : nullptr;
    if (!function) {
        throw RuntimeError("undefined intrinsic: Test." + name, location);
    }
    return function->native(std::move(args));
}

auto Evaluator::evalBody(const std::vector<ast::ExprPtr>& body) -> ValuePtr {
    // An empty body answers nothing, the unit value BEAM gives it too: it was
    // None here and `ok` there, so `IO.printLine(f(1))` for an `f` that does
    // nothing printed an empty line on one and `:ok` on the other.
    ValuePtr last = Value::unit();
    for (const auto& expr : body) {
        if (expr) {
            last = eval(*expr);
        }
    }
    return last;
}

auto Evaluator::evalScopedBody(const std::vector<ast::ExprPtr>& body) -> ValuePtr {
    pushEnv();
    try {
        auto result = evalBody(body);
        popEnv();
        return result;
    } catch (...) {
        popEnv();
        throw;
    }
}

auto Evaluator::evalScoped(const ast::Expr& expr) -> ValuePtr {
    pushEnv();
    try {
        auto result = eval(expr);
        popEnv();
        return result;
    } catch (...) {
        popEnv();
        throw;
    }
}

auto Evaluator::eval(const ast::Expr& expr) -> ValuePtr {
    // A plain `T` passed for a defaulted `T?` parameter is its `Just`
    // (kexhq/kex#446): the value, evaluated once, then wrapped. First, so
    // nothing throws between marking the argument and entering it again.
    if (!m_programs.empty() && m_programs.passedAsJust(expr)) [[unlikely]] {
        if (m_justUnwrapped == &expr) {
            m_justUnwrapped = nullptr;
        } else {
            m_justUnwrapped = &expr;
            return wrappedSuccess("Just", eval(expr));
        }
    }
    checkDeadline();
    // An expression nested past what the stack holds (src/common/stack_guard.hxx),
    // a little past where a call's own check (callFunction) says which
    // function recursed too deeply.
    if (kex::stack::nearEnd(128 * 1024)) [[unlikely]] {
        throw RuntimeError("stack overflow: nested too deeply", expr.location);
    }
    if (m_sandbox && ++m_sandboxSteps > m_sandbox->maxSteps) [[unlikely]] {
        throw SandboxViolation(
            SandboxViolation::Kind::StepLimit,
            "Evaluator sandbox: step limit reached (maxSteps: " +
                std::to_string(m_sandbox->maxSteps) + ")",
            m_sandbox->maxSteps);
    }
    // A call that passes its callee the types it needs (§12 step 7): evaluated
    // here, in the caller's frame, so a type the caller was handed passes on.
    struct TypeFrame {
        std::vector<std::unordered_map<std::string, ValuePtr>>* frames = nullptr;
        ~TypeFrame() {
            if (frames) {
                frames->pop_back();
            }
        }
    } typeFrame;
    if (!m_programs.empty()) {
        if (const auto* arguments = m_programs.typeArgumentsOf(expr)) {
            std::unordered_map<std::string, ValuePtr> frame;
            for (const auto& argument : *arguments) {
                if (auto value = typeArgumentValue(argument)) {
                    frame.emplace(argument.letter, std::move(value));
                }
            }
            m_typeFrames.push_back(std::move(frame));
            typeFrame.frames = &m_typeFrames;
        }
    }
    // A fault that names no place yet takes this expression's, when it is a
    // call the program wrote (locatedFault).
    try {
        return evalNode(expr);
    } catch (const CompileTimeEffect& effect) {
        if (!effect.where() && writtenCall(expr)) {
            throw CompileTimeEffect(effect.call(), expr.location);
        }
        throw;
    } catch (const ProgramError& fault) {
        if (auto located = locatedFault(fault, expr)) {
            throw *located;
        }
        throw;
    }
}

auto Evaluator::evalNode(const ast::Expr& expr) -> ValuePtr {
    return std::visit(
        [this, &expr](const auto& node) -> ValuePtr {
            using T = std::decay_t<decltype(node)>;

            if constexpr (std::is_same_v<T, ast::IntLiteral>) {
                // An integer literal a Float takes is a float (decision 2).
                if (m_programs.literalIsFloat(expr)) {
                    const double v = std::strtod(node.value.c_str(), nullptr);
                    if (auto error = nonFiniteFloatError(v, "Float literal " + node.value)) {
                        throw RuntimeError(*error, expr.location);
                    }
                    return Value::floating(v);
                }
                try {
                    return Value::integer(std::stoll(node.value));
                } catch (const std::out_of_range&) {
                    // Too big for int64_t — Integer is arbitrary precision by
                    // default, so this is a normal value, not an error.
                    return Value::bigInteger(mpz_class(node.value));
                }
            } else if constexpr (std::is_same_v<T, ast::FloatLiteral>) {
                // The lexer already refuses a literal too large for a double
                // (1.0e999); this guards an AST built some other way. strtod,
                // not std::stod: stod throws on underflow too, and a subnormal
                // literal (5.0e-324) is a Float, as on the BEAM.
                const double v = std::strtod(node.value.c_str(), nullptr);
                if (auto error = nonFiniteFloatError(v, "Float literal " + node.value)) {
                    throw RuntimeError(*error, expr.location);
                }
                return Value::floating(v);
            } else if constexpr (std::is_same_v<T, ast::GeneratedDecl>) {
                // `let %name(...)` — RECORD a declaration rather than binding
                // anything. Only meaningful during compile-time evaluation; at
                // runtime the expansion pass has already replaced it, so reaching
                // here means the pass did not run.
                std::string name;
                if (node.name) {
                    auto resolved = eval(*node.name);
                    if (auto* text = std::get_if<StringValue>(&resolved->data)) {
                        name = text->value;
                    } else if (auto* atom = std::get_if<AtomValue>(&resolved->data)) {
                        name = atom->name;
                    } else {
                        name = resolved->toString();
                    }
                }
                // Snapshot the compile-time scope the body closes over. Innermost
                // binding wins, and the global scope is excluded: those names still
                // exist at runtime and must NOT be baked in as literals.
                std::unordered_map<std::string, ValuePtr> bindings;
                for (auto scope = m_env; scope && scope != m_globalEnv; scope = scope->parent()) {
                    for (const auto& bound : scope->names()) {
                        bindings.emplace(bound, scope->get(bound));
                    }
                }
                // A generated `make` may hold driver loops of its own. Run them
                // HERE, in the scope that has this make's loop variable bound, and
                // take whatever they declared as this make's functions — they are
                // not top-level declarations and must not be recorded as such.
                std::vector<GeneratedDeclaration> nested;
                if (const auto* makeTemplate =
                        std::get_if<std::shared_ptr<ast::MakeDef>>(&node.function)) {
                    if (*makeTemplate) {
                        const auto before = m_generatedDeclarations.size();
                        for (const auto& item : (*makeTemplate)->body) {
                            if (const auto* driver = std::get_if<ast::ExprPtr>(&item)) {
                                if (*driver) {
                                    eval(**driver);
                                }
                            }
                        }
                        nested.assign(
                            std::make_move_iterator(
                                m_generatedDeclarations.begin() + static_cast<long>(before)),
                            std::make_move_iterator(m_generatedDeclarations.end()));
                        m_generatedDeclarations.resize(before);
                    }
                }
                // `-> Measure<%{dimension}>`: the type each splice names, now,
                // while the loop variables it reads are bound.
                std::vector<ValuePtr> typeSplices;
                if (const auto* functionTemplate =
                        std::get_if<std::shared_ptr<ast::FunctionDef>>(&node.function);
                    functionTemplate && *functionTemplate) {
                    ast::forEachSignatureTypeSplice(
                        std::as_const(**functionTemplate), [&](const ast::TypeExpr& type) {
                            typeSplices.push_back(eval(*std::get<ast::TypeSplice>(type.kind).expr));
                        });
                }
                m_generatedDeclarations.push_back(
                    {std::move(name), node.function, std::move(bindings), expr.location,
                     std::move(nested), std::move(typeSplices)});
                return Value::unit();
            } else if constexpr (std::is_same_v<T, ast::StringLiteral>) {
                if (node.parts.empty()) {
                    return Value::string(node.value);
                }
                // The parser already split the body and wrapped each interpolated
                // expression in its show-protocol call, so every value here
                // evaluates to a String the prelude produced. Concatenate.
                std::string result;
                for (size_t i = 0; i < node.parts.size(); i++) {
                    result += node.parts[i];
                    if (i < node.values.size() && node.values[i]) {
                        result += eval(*node.values[i])->toString();
                    }
                }
                return Value::string(result);
            } else if constexpr (std::is_same_v<T, ast::CharLiteral>) {
                return Value::character(node.value);
            } else if constexpr (std::is_same_v<T, ast::BoolLiteral>) {
                return Value::boolean(node.value);
            } else if constexpr (std::is_same_v<T, ast::AtomLiteral>) {
                return Value::atom(node.name);
            } else if constexpr (std::is_same_v<T, ast::ThisExpr>) {
                auto val = m_env->get("this");
                if (!val) {
                    throw RuntimeError("'this' used outside of a `make` function", expr.location);
                }
                return val;
            } else if constexpr (std::is_same_v<T, ast::Identifier>) {
                // A function whose parameters all have defaults, named bare, is
                // called with them: the `name()` the checker decided for it
                // (kexhq/kex#1164).
                if (const auto* decided = m_programs.defaultedCallOf(expr)) {
                    return eval(*decided);
                }
                // A module member is stored under `Module::name`. An unexported
                // one is reachable no other way: a public binding only answered
                // the bare name because `using` had copied it into the importer's
                // scope, so `private do let defaultPort = 3000 end` was invisible
                // to every function in its own module. Unless a local binding
                // hides it, it comes before a top-level one of the same name:
                // `step` in `module Grid` is Grid's own (kexhq/kex#1468).
                ValuePtr val;
                if (m_env->bindsBefore(node.name, m_globalEnv.get())) {
                    val = m_env->get(node.name);
                }
                for (auto scope = m_currentModule; !val && !scope.empty();) {
                    val = m_env->get(kex::mangle::qualify(scope, node.name));
                    const auto dot = scope.rfind('.');
                    if (dot == std::string::npos) {
                        break;
                    }
                    scope.resize(dot);
                }
                if (!val) {
                    val = m_env->get(node.name);
                }
                // `blockOnly`: one of a `make` block of this module's own.
                const auto siblingCall = [&](bool blockOnly) -> ValuePtr {
                    // A bare reference to one of the enclosing `make` block's own
                    // PARAMETERLESS functions — the identifier form of the
                    // implicit-receiver call rule: `seed` means `this.seed`
                    // exactly as `decorate(x)` means `this.decorate(x)`
                    // (kexhq/kex#292). Only a function whose every argument is the
                    // receiver qualifies; one taking explicit arguments keeps
                    // reading as undefined here, as it does on BEAM.
                    if (auto receiver = m_env->get("this")) {
                        std::vector<ValuePtr> withReceiver{receiver};
                        auto resolvedName = resolveFunctionName(receiver, node.name, &withReceiver);
                        if (resolvedName != node.name &&
                            (m_env->get(resolvedName) || m_functionValues.count(resolvedName))) {
                            auto parameterless = [&](const std::string& resolved) {
                                auto defs = m_functionDefs.find(resolved);
                                if (defs == m_functionDefs.end()) {
                                    return false;
                                }
                                if (blockOnly &&
                                    !std::ranges::any_of(defs->second, [&](const auto* d) {
                                        const auto owner = m_makeModules.find(d);
                                        return owner != m_makeModules.end() &&
                                               owner->second.module == m_currentModule;
                                    })) {
                                    return false;
                                }
                                for (const auto* d : defs->second) {
                                    if (!d) {
                                        continue;
                                    }
                                    for (const auto& c : d->clauses) {
                                        if (c.params.empty() || ast::takesReceiverPattern(c)) {
                                            return true;
                                        }
                                    }
                                }
                                return false;
                            };
                            if (parameterless(resolvedName)) {
                                return callFunction(
                                    resolvedName, std::move(withReceiver), {}, expr.location);
                            }
                        }
                    }
                    return nullptr;
                };
                // One of the block's own comes before an imported function, as
                // it does where it is called with arguments (kexhq/kex#1462).
                if (const auto* function = val ? std::get_if<FunctionValue>(&val->data) : nullptr;
                    function && isOtherModules(*function)) {
                    if (auto called = siblingCall(true)) {
                        return called;
                    }
                }
                if (!val) {
                    if (auto called = siblingCall(false)) {
                        return called;
                    }
                    throw RuntimeError("undefined variable: " + node.name, expr.location);
                }
                return autoCallZeroArgConstant(node.name, val, &expr);
            } else if constexpr (std::is_same_v<T, ast::LetExpr>) {
                auto value = node.value ? eval(*node.value) : Value::none();
                // A local `let UPPER = ...` is a constant: call the zero-arg
                // function now and bind its value (kexhq/kex#603). Top-level
                // constants stay lazy (auto-called at each use); a local one
                // evaluates once, like every other local binding. The closure's
                // own frame keeps a `return` inside the body from escaping.
                if (ast::isLocalConstantBind(node.pattern, node.value)) {
                    if (auto* func = std::get_if<FunctionValue>(&value->data);
                        func && func->native) {
                        auto savedEnv = m_env;
                        try {
                            value = func->native({});
                        } catch (...) {
                            m_env = savedEnv;
                            throw;
                        }
                    }
                }
                if (node.pattern) {
                    bindPattern(
                        *node.pattern, value, expr.location,
                        /*isMutable=*/false);
                }
                return value;
            } else if constexpr (std::is_same_v<T, ast::VarExpr>) {
                auto value = node.value ? eval(*node.value) : Value::none();
                if (node.pattern) {
                    bindPattern(
                        *node.pattern, value, expr.location,
                        /*isMutable=*/true);
                }
                return value;
            } else if constexpr (std::is_same_v<T, ast::AssignExpr>) {
                auto value = node.value ? eval(*node.value) : Value::none();
                if (!m_env->has(node.name)) {
                    throw RuntimeError("undefined variable: " + node.name, expr.location);
                }
                if (!m_env->isMutable(node.name)) {
                    throw RuntimeError(
                        "cannot assign to immutable binding: " + node.name, expr.location);
                }
                if (!node.path.empty()) {
                    if (node.path.size() != 1) {
                        throw RuntimeError(
                            "Nested record-field assignment is not supported", expr.location);
                    }
                    auto current = m_env->get(node.name);
                    auto* record = current ? std::get_if<RecordValue>(&current->data) : nullptr;
                    if (!record) {
                        throw RuntimeError(
                            "field assignment requires a record binding", expr.location);
                    }
                    if (!record->fields.count(node.path.front())) {
                        throw RuntimeError(
                            "Record " + record->typeName + " has no field: " + node.path.front(),
                            expr.location);
                    }
                    auto fields = record->fields;
                    fields[node.path.front()] = value;
                    value = Value::record(record->typeName, std::move(fields));
                }
                m_env->set(node.name, value);
                // The assigned value, matching BEAM lowering (which yields the
                // new SSA binding). Returning None made the REPL print
                // "=> None : Optional" for `n = n + 5`.
                return value;
            } else if constexpr (std::is_same_v<T, ast::BinaryOp>) {
                // Short-circuit && and || before evaluating rhs — unless the left
                // side's type overloads the operator (kexhq/kex#507). An overload
                // builds a value from both sides, so both are evaluated.
                auto overloaded = [&](const ValuePtr& left, const char* symbol) {
                    return left && !std::holds_alternative<BoolValue>(left->data) &&
                           resolveFunctionName(left, symbol) != symbol;
                };
                if (node.op == TokenType::AmpAmp) {
                    auto left = node.left ? eval(*node.left) : Value::none();
                    if (overloaded(left, "&&")) {
                        return evalBinaryOp(
                            node.op, left, node.right ? eval(*node.right) : Value::none(),
                            expr.location);
                    }
                    if (!left || !left->isTrue()) {
                        return Value::boolean(false);
                    }
                    auto right = node.right ? eval(*node.right) : Value::none();
                    return Value::boolean(right && right->isTrue());
                }
                if (node.op == TokenType::PipePipe) {
                    auto left = node.left ? eval(*node.left) : Value::none();
                    if (overloaded(left, "||")) {
                        return evalBinaryOp(
                            node.op, left, node.right ? eval(*node.right) : Value::none(),
                            expr.location);
                    }
                    if (left && left->isTrue()) {
                        return Value::boolean(true);
                    }
                    auto right = node.right ? eval(*node.right) : Value::none();
                    return Value::boolean(right && right->isTrue());
                }
                auto left = node.left ? eval(*node.left) : Value::none();
                auto right = node.right ? eval(*node.right) : Value::none();
                // A plain number lifted into a `Numeric` type (`2 - z`, kexhq/kex#894):
                // the operands taken left first, then what the checker decided the
                // operator stands for, `__liftRight.fromNumber(__liftLeft) - __liftRight`.
                if (const auto* lifted = m_programs.liftedOperatorOf(expr)) {
                    struct Restore {
                        Evaluator& evaluator;
                        std::shared_ptr<Environment> env;
                        ~Restore() {
                            evaluator.m_env = std::move(env);
                        }
                    } restore{*this, m_env};
                    m_env = std::make_shared<Environment>(m_env);
                    m_env->define("__liftLeft", left);
                    m_env->define("__liftRight", right);
                    return eval(**lifted);
                }
                // A distinct type's own operator, as the checker decided it
                // (an Operator target): the value is the bare backing pair, so
                // runtime dispatch found nothing and said "Cannot add Tuple and
                // Tuple".
                const auto& target = m_programs.targetOf(node);
                // `2 * z` as `z * 2`, through the right type's overload, as the
                // checker decided it (kexhq/kex#894): taken left first, applied
                // swapped.
                if (target.kind == hir::TargetKind::Operator && target.swapped) {
                    std::swap(left, right);
                }
                if (target.kind == hir::TargetKind::Operator &&
                    m_erasedReceiverTypes.contains(target.owner)) {
                    const auto candidate =
                        ownFunctionName(target.owner, std::string(tokenTypeName(node.op)));
                    if (!candidate.empty()) {
                        return callFunction(candidate, {left, right}, {}, expr.location);
                    }
                }
                return evalBinaryOp(node.op, left, right, expr.location);
            } else if constexpr (std::is_same_v<T, ast::UnaryOp>) {
                auto operand = node.operand ? eval(*node.operand) : Value::none();
                // A type's own unary `-` (`let -()`), as the checker decided it:
                // resolved on the operand like a function taking only `this`.
                if (const auto& target = m_programs.targetOf(node);
                    target.kind == hir::TargetKind::Operator ||
                    target.kind == hir::TargetKind::Dispatch) {
                    std::vector<ValuePtr> operatorArgs{operand};
                    const std::string symbol(tokenTypeName(node.op));
                    if (auto function = resolveFunctionName(operand, symbol, &operatorArgs);
                        function != symbol) {
                        return callFunction(function, {operand}, {}, expr.location);
                    }
                }
                return evalUnaryOp(node.op, operand, expr.location);
            } else if constexpr (std::is_same_v<T, ast::FunctionCall>) {
                if (const auto builtin = testBuiltinCalled(node)) {
                    return evalTestBuiltin(*builtin, node, expr.location);
                }
                // `f(x, a)` the checker decided as `x.f(a)` (kexhq/kex#1588).
                if (const auto* decided = m_programs.letterReceiverCallOf(expr)) {
                    return evalLetterReceiverCall(*decided, node.args, node.block);
                }
                std::vector<ValuePtr> args;
                for (const auto& arg : node.args) {
                    args.push_back(showErasedArgument(
                        expr, args.size(), arg.get(), arg ? eval(*arg) : Value::none()));
                }
                NamedArgs namedArgs;
                for (const auto& [name, val] : node.namedArgs) {
                    namedArgs.push_back({name, val ? eval(*val) : Value::none()});
                }
                // Handle block as last arg (lambda)
                if (node.block) {
                    args.push_back(eval(**node.block));
                }
                const auto selectedOverload = selectOverload(expr);
                // `size(1)` inside `make Bag`, the checker says, is `this.size(1)`.
                if (const auto& target = m_programs.targetOf(node); target.onThis) {
                    const auto self = m_env->get("this");
                    if (auto own = ownFunctionName(
                            target.owner.substr(0, target.owner.find('<')), node.name);
                        self && !own.empty()) {
                        args.insert(args.begin(), self);
                        return callFunction(
                            own, std::move(args), std::move(namedArgs), expr.location);
                    }
                }
                return callFunction(
                    node.name, std::move(args), std::move(namedArgs), expr.location);
            } else if constexpr (std::is_same_v<T, ast::TaggedLiteral>) {
                std::vector<ValuePtr> parts;
                parts.reserve(node.parts.size());
                for (const auto& part : node.parts) {
                    parts.push_back(Value::string(part));
                }
                std::vector<ValuePtr> values;
                values.reserve(node.values.size());
                for (const auto& value : node.values) {
                    values.push_back(value ? eval(*value) : Value::none());
                }
                return callFunction(
                    node.tag, {Value::list(std::move(parts)), Value::list(std::move(values))}, {},
                    expr.location);
            } else if constexpr (std::is_same_v<T, ast::DotCall>) {
                // `Shapes.size(["x"])` as much as a bare `size(["x"])`.
                const auto selectedOverload = selectOverload(expr);
                // `T.combine(a, b)` through `T is Monoid` is `a.combine(b)`: the
                // checker decided `__letterSelf.combine(__letterArg1)` (kexhq/kex#907),
                // run with those names bound to the arguments, evaluated in order.
                if (const auto* decided = m_programs.letterReceiverCallOf(expr)) {
                    return evalLetterReceiverCall(*decided, node.args, node.block);
                }
                // `X.module` and `info.supports?(:f)` (#857, #856): what the
                // checker knows of the module, judged against this walker's
                // intrinsics. The receiver of `X.module` is a module path, no
                // value, so it is not evaluated.
                if (node.name == names::kModuleMember) {
                    if (const auto* info = m_programs.moduleInfoOf(node)) {
                        return moduleInfoValue(*info);
                    }
                    throw RuntimeError(
                        "`.module` is answered by the checker, which --no-check skips",
                        expr.location);
                }
                if (node.name == names::kSupportsCall && node.receiver) {
                    if (const auto* name = m_programs.supportsNameOf(node)) {
                        return moduleSupports(eval(*node.receiver), *name);
                    }
                }
                // A qualified type named as a value (`App.Models.User`) is its
                // `Type` record, as a bare one is.
                if (node.args.empty()) {
                    if (auto value = m_programs.typeValueOf(expr)) {
                        return structuredTypeValue(*value);
                    }
                }
                // `Type.of(x)` where the checker typed the argument concretely:
                // build the answer from what it recorded. The value cannot know a
                // Result's unused half or an empty list's element type, so this
                // has to win over the runtime fallback — and it must sit ahead of
                // every dispatch path below, since a namespace call returns from
                // one of those.
                if (const auto* recorded = m_programs.typeOfAnswer(node)) {
                    // A value argument still runs (it may have effects); one
                    // that NAMES a function does not — `Date.parse` on its own
                    // is a call missing its argument.
                    if (recorded->evaluateArgument) {
                        for (const auto& arg : node.args) {
                            if (arg) {
                                eval(*arg);
                            }
                        }
                    }
                    return structuredTypeValue(recorded->type);
                }

                // The calls the checker decided by what they name.
                switch (const auto& target = m_programs.targetOf(node); target.kind) {
                    case hir::TargetKind::Conversion:
                        if (node.receiver) {
                            return evalConversion(*node.receiver, target.owner);
                        }
                        break;
                    case hir::TargetKind::TypeTest:
                        if (node.receiver) {
                            return evalTypeTest(eval(*node.receiver), target.owner);
                        }
                        break;
                    case hir::TargetKind::Builtin:
                        if (names::isIntrinsicPath(target.owner)) {
                            return evalIntrinsicCall(node, target.owner, expr.location);
                        }
                        break;
                    // Interop is the BEAM's own (#856).
                    case hir::TargetKind::Foreign:
                        throw RuntimeError(
                            target.owner + " is not supported on " +
                                std::string(names::kWalkerSpokenName) + "; see kex --features",
                            expr.location);
                    case hir::TargetKind::Constructor:
                        // A nullary constructor written through its module
                        // (`Roles.Admin`): the value its tag is bound to.
                        // A module's constructor is bound under its module, the module
                        // of the ADT the checker named (`Units.Data` for
                        // `Units.Data.DataUnit`), a top-level one by its bare name.
                        if (node.args.empty() && node.namedArgs.empty() && !node.block) {
                            const auto module = kex::mangle::scopeOf(target.owner);
                            for (const auto& binding :
                                 {module.empty() ? node.name
                                                 : kex::mangle::qualify(module, node.name),
                                  node.name}) {
                                if (auto value = m_env->get(binding);
                                    value && std::holds_alternative<VariantValue>(value->data)) {
                                    return value;
                                }
                            }
                        }
                        break;
                    default: break;
                }
                // Pre-check: if the receiver is a bare UpperIdentifier that isn't
                // in the environment and isn't a known variant, treat it as a
                // namespace call WITHOUT evaluating the receiver — so that an
                // unknown name like `Stream` or `NotANamespace` becomes a namespace
                // dispatch rather than throwing "Undefined identifier" here.
                // This must run before eval(*node.receiver) to avoid the throw.
                std::string namespaceName;
                bool isNamespaceCall = false;
                // In a checked run, a dotted receiver names a module only where
                // the checker decided so (`ModuleReference`): `Console.RESET` is a
                // constant, and probing for a file that defines it reloaded
                // `console.kex` from source, unchecked, at every use.
                const auto* dottedReceiver =
                    node.receiver ? std::get_if<ast::DotCall>(&node.receiver->kind) : nullptr;
                const bool mayNameModule =
                    m_programs.empty() || !dottedReceiver ||
                    m_programs.targetOf(*dottedReceiver).kind == hir::TargetKind::ModuleReference;
                if (node.receiver && mayNameModule) {
                    if (auto path = ast::writtenModulePath(*node.receiver);
                        path && path->find('.') != std::string::npos) {
                        if (m_moduleRegistry.contains(*path)) {
                            namespaceName = *path;
                            isNamespaceCall = true;
                        } else {
                            module::Resolver resolver(m_moduleRoots);
                            if (resolver.resolve(*path, m_currentModule)) {
                                try {
                                    namespaceName =
                                        ensureModuleLoaded(*path, expr.location, m_currentModule);
                                    isNamespaceCall = true;
                                } catch (const RuntimeError& error) {
                                    if (std::string(error.what())
                                            .find("resolved file does not define module ") ==
                                        std::string::npos) {
                                        throw;
                                    }
                                }
                            }
                        }
                    }
                }
                // In a call the checker decided, a capitalised receiver it typed is
                // a value (a constructor, a constant): only an untyped one, or a
                // type named as a value (`Type<Roles>`), names a module or a type.
                const bool receiverIsValue = [&] {
                    // A function `make Type<X>` declares, through X's name
                    // (`Point.origin`): called on the type value X.
                    if (!m_programs.empty() && node.receiver &&
                        m_programs.calledTypeValue(*node.receiver)) {
                        return true;
                    }
                    if (!node.receiver ||
                        m_programs.targetOf(node).kind == hir::TargetKind::Undecided) {
                        return false;
                    }
                    const auto type = m_programs.typeOf(*node.receiver);
                    const auto* named =
                        type ? std::get_if<semantic::NamedType>(&type->kind) : nullptr;
                    return type && !(named && named->name == names::kTypeRecord);
                }();
                if (!isNamespaceCall && node.receiver && !receiverIsValue) {
                    if (auto* upperIdent =
                            std::get_if<ast::UpperIdentifier>(&node.receiver->kind)) {
                        bool isKnownVariant = m_variantParent.count(upperIdent->name) > 0;
                        // `A.identity`: the type the call passed for A.
                        ValuePtr existing;
                        // A single capital is a type letter wherever it stands
                        // (no type is named with one), so a prelude function's
                        // `F.wrap`, whose program decided it apart, reads its
                        // frame too.
                        if (m_programs.typeVariableReceiverOf(expr) == upperIdent->name ||
                            upperIdent->name.size() == 1) {
                            existing = passedType(upperIdent->name);
                        }
                        if (!existing) {
                            existing = m_env->get(upperIdent->name);
                        }
                        // A constant declared inside a module is stored under its
                        // qualified lexical name (`Validators::TYPES`). Resolve it
                        // before deciding an uppercase receiver must be a module;
                        // the ordinary UpperIdentifier evaluator already follows
                        // this same enclosing-module search.
                        for (auto scope = m_currentModule; !existing && !scope.empty();) {
                            existing = m_env->get(kex::mangle::qualify(scope, upperIdent->name));
                            const auto dot = scope.rfind('.');
                            if (dot == std::string::npos) {
                                break;
                            }
                            scope.resize(dot);
                        }
                        // A constructor with values is a function here (`Bits`
                        // of `Bits(Integer)`), one without is its value: as a
                        // receiver either gives way to a module of the name
                        // (kexhq/kex#1459).
                        const bool isConstructor =
                            existing && (std::holds_alternative<VariantValue>(existing->data) ||
                                         (isKnownVariant &&
                                          std::holds_alternative<FunctionValue>(existing->data)));
                        module::Resolver resolver(m_moduleRoots);
                        const bool sourceModuleExists =
                            resolver.resolve(upperIdent->name, m_currentModule).has_value();
                        if (existing && std::holds_alternative<ModuleValue>(existing->data)) {
                            namespaceName = std::get<ModuleValue>(existing->data).name;
                            // A module a `using` bound under this name gives way
                            // to the module the name spells when only that one
                            // has the function, as in the checker
                            // (TypeChecker::resolveImportedModulePath): after
                            // `using Mock`, `IO` is `Mock.IO`, yet
                            // `IO.printLine` is the prelude's, and calling
                            // `Mock.IO.printLine` failed at run time.
                            if (namespaceName != upperIdent->name &&
                                !m_env->get(kex::mangle::qualify(namespaceName, node.name)) &&
                                m_env->get(kex::mangle::qualify(upperIdent->name, node.name))) {
                                namespaceName = upperIdent->name;
                            }
                            isNamespaceCall = true;
                        } else if (
                            (m_moduleRegistry.contains(upperIdent->name) || sourceModuleExists) &&
                            (!existing || isConstructor)) {
                            namespaceName =
                                m_moduleRegistry.contains(upperIdent->name)
                                    ? upperIdent->name
                                    : ensureModuleLoaded(
                                          upperIdent->name, expr.location, m_currentModule);
                            isNamespaceCall = true;
                        } else if (isConstructor) {
                            // A constructor and a module the `using`s bring under
                            // one name (`TCP` from `using Net` and from `using
                            // Net.Socket`): as a receiver the name is the module.
                            if (auto module = usingModuleNamed(upperIdent->name, expr)) {
                                namespaceName = *module;
                                isNamespaceCall = true;
                            }
                        } else if (
                            existing && m_moduleRegistry.contains(upperIdent->name) &&
                            m_env->get(kex::mangle::qualify(upperIdent->name, node.name))) {
                            // A type named like the module it is declared in,
                            // brought in bare (`using DateTime, only:
                            // [DateTime]`): `DateTime.utcNow()` is still the
                            // module's function. Read as a call on the type,
                            // it reached the nearest `utcNow`, and `Date`'s
                            // own called itself until the stack ran out.
                            namespaceName = upperIdent->name;
                            isNamespaceCall = true;
                        } else if (!isKnownVariant && !existing) {
                            auto resolved =
                                (!m_currentModule.empty())
                                    ? m_env->get(
                                          kex::mangle::qualify(m_currentModule, upperIdent->name))
                                    : ValuePtr{};
                            if (resolved && std::holds_alternative<ModuleValue>(resolved->data)) {
                                namespaceName = std::get<ModuleValue>(resolved->data).name;
                            } else if (
                                auto aliased =
                                    resolveNamespaceAlias(upperIdent->name, expr.location)) {
                                namespaceName = *aliased;
                            } else {
                                namespaceName = upperIdent->name;
                            }
                            isNamespaceCall = true;
                        }
                    }
                }

                // Of modules sharing a name (the prelude's `Float` and
                // `Culture.Float` under `using Culture`, or a program's own
                // `Loc.Float` under `using Loc`), the one whose function the
                // checker selected for the call's arguments: the module the
                // `using` bound the name to answers only the calls it fits.
                if (isNamespaceCall && !m_programs.empty()) {
                    const auto lastSegment = [](const std::string& path) {
                        const auto dot = path.rfind('.');
                        return dot == std::string::npos ? path : path.substr(dot + 1);
                    };
                    if (const auto* selected = m_programs.selectedSignatureOf(expr)) {
                        const auto module = kex::mangle::scopeOf(selected->name);
                        if (!module.empty() && module != namespaceName &&
                            lastSegment(module) == lastSegment(namespaceName)) {
                            namespaceName = module;
                        }
                    }
                }

                // `Clock.now()` inside `with Clock = FrozenClock { ... }` must
                // reach the replacement. Turning it into an ordinary value
                // receiver sends it through the same UFCS dispatch a dot call
                // on that record would take (kexhq/kex#143).
                ValuePtr capabilityOverride;
                if (node.receiver) {
                    if (auto path = ast::writtenModulePath(*node.receiver)) {
                        const auto capability = canonicalCapability(*path);
                        if (auto bound = lookupCapability(capability);
                            bound && capabilityMember(capability, node.name)) {
                            capabilityOverride = bound;
                            isNamespaceCall = false;
                            namespaceName.clear();
                        }
                    }
                }
                auto receiver = capabilityOverride
                                    ? capabilityOverride
                                    : ((!isNamespaceCall && node.receiver) ? eval(*node.receiver)
                                                                           : Value::none());

                // `self.after(d).slot(args)`: the slot's message, scheduled through
                // `Delayed.deliver` (Process.Timers).
                if (const auto* delayed = std::get_if<RecordValue>(&receiver->data);
                    delayed && delayed->typeName == kex::names::kDelayedType &&
                    m_castSlots.contains(node.name)) {
                    std::vector<ValuePtr> slotArgs;
                    for (const auto& arg : node.args) {
                        slotArgs.push_back(arg ? eval(*arg) : Value::none());
                    }
                    std::vector<ValuePtr> deliverArgs{
                        receiver, Value::record(
                                      "SlotMessage", {{"function", Value::string(node.name)},
                                                      {"args", Value::list(std::move(slotArgs))}})};
                    return callFunction(
                        resolveFunctionName(receiver, "deliver", &deliverArgs),
                        std::move(deliverArgs), {}, expr.location);
                }
                // Serving calls cross the scheduler boundary.  The state is owned
                // by the server fiber; the handle only contributes its default
                // timeout, with `within:` overriding this one call.
                // The handle functions below are answered here; a slot is a message;
                // any other name (`watch`, `after`, or a function a module wrote in
                // `make Server<X>` for its own servers) is an ordinary call.
                const auto* server = std::get_if<ServerValue>(&receiver->data);
                static const std::unordered_set<std::string> handleFunctions{
                    "within", "process", "timeout", "link", "unlink", "monitor", "alive?"};
                // Whether it is a slot, the checker said; a call it did not resolve
                // (a server read back as `Any`) is told by the slot names.
                const auto& checked = m_programs.targetOf(node);
                const bool slot = !checked.function.empty() ? checked.servingSlot
                                                            : m_slotNames.contains(node.name);
                if (server && (node.name == "watch" || node.name == "after" ||
                               (!slot && !handleFunctions.contains(node.name)))) {
                    server = nullptr;
                }
                if (server) {
                    // A handle Server.of gave reaches the server registered now.
                    const auto* handle = server;
                    ServerValue resolved = *handle;
                    resolved.pid = handle->scheduler->serverPid(*handle);
                    server = &resolved;
                    if (node.name == "within") {
                        if (node.args.size() != 1) {
                            throw RuntimeError("Server.within expects one timeout", expr.location);
                        }
                        const auto milliseconds = timeoutMilliseconds(eval(*node.args[0]));
                        if (!milliseconds) {
                            throw RuntimeError(
                                "Server.within expects a Duration or Integer milliseconds",
                                expr.location);
                        }
                        ServerValue timed = *handle;
                        timed.timeoutMs = *milliseconds;
                        return Value::server(std::move(timed));
                    }
                    if (node.name == "process") {
                        return Value::process(server->pid, server->scheduler);
                    }
                    if (node.name == "timeout") {
                        return Value::integer(server->timeoutMs);
                    }
                    if (node.name == "link") {
                        server->scheduler->link(server->pid);
                        return Value::unit();
                    }
                    if (node.name == "unlink") {
                        server->scheduler->unlink(server->pid);
                        return Value::unit();
                    }
                    // The walker has passive link bookkeeping but no DOWN-signal
                    // model yet. Answer the inert Reference Process.monitor
                    // does, without accidentally dispatching a serving slot
                    // named `monitor`.
                    if (node.name == "monitor") {
                        return Value::record(
                            "Reference", {{"id", Value::integer(m_nextMonitor++)}});
                    }
                    if (node.name == "alive?") {
                        return Value::boolean(server->scheduler->isAlive(server->pid));
                    }
                    std::vector<ValuePtr> slotArgs;
                    for (const auto& arg : node.args) {
                        slotArgs.push_back(arg ? eval(*arg) : Value::none());
                    }
                    // A cast when the checker said so (the slot's target, as
                    // lowering reads it); by the slot's declaration otherwise.
                    const auto* target = &m_programs.targetOf(node);
                    const bool isCast = target && target->kind == hir::TargetKind::Imported
                                            ? target->servingCast
                                            : m_castSlots.count(node.name) > 0;
                    if (isCast) {
                        server->scheduler->castServer(server->pid, node.name, std::move(slotArgs));
                        return Value::unit();
                    }
                    std::optional<int64_t> timeout = server->timeoutMs;
                    for (const auto& [name, value] : node.namedArgs) {
                        if (name == "within") {
                            auto configured = value ? eval(*value) : Value::none();
                            if (const auto ms = timeoutMilliseconds(configured)) {
                                timeout = *ms;
                            } else if (auto* atom = std::get_if<AtomValue>(&configured->data);
                                       atom && atom->name == "infinity") {
                                timeout.reset();
                            }
                        }
                    }
                    auto result = server->scheduler->callServer(
                        server->pid, node.name, std::move(slotArgs), timeout);
                    auto answer =
                        result
                            ? *result
                            : Value::error(Value::variant("Timeout", "MessageError.MessageError"));
                    // A slot that can refuse answers its sender in one level:
                    // `T or! SlotError<E>` (kex_intrinsic_process:flatten_slot).
                    if (target && target->servingRefusable) {
                        const auto* outer = std::get_if<VariantValue>(&answer->data);
                        if (outer && !outer->args.empty()) {
                            if (outer->tag == kex::names::kErrorConstructor) {
                                return Value::error(
                                    Value::variant(
                                        "Failed", "SlotError.SlotError", {outer->args.front()}));
                            }
                            const auto* inner =
                                std::get_if<VariantValue>(&outer->args.front()->data);
                            if (inner && inner->tag == kex::names::kErrorConstructor &&
                                !inner->args.empty()) {
                                return Value::error(
                                    Value::variant(
                                        "Refused", "SlotError.SlotError", {inner->args.front()}));
                            }
                            if (inner && !inner->args.empty()) {
                                return Value::ok(inner->args.front());
                            }
                        }
                    }
                    return answer;
                }

                // Namespace access: ModuleValue (registered modules like IO, Math,
                // File, Integer) or empty-record placeholders for user record types
                // used as static-function namespaces (Vector2D, etc.).
                if (!isNamespaceCall) {
                    if (auto* mod = std::get_if<ModuleValue>(&receiver->data)) {
                        isNamespaceCall = true;
                        namespaceName = mod->name;
                    } else if (auto* rec = std::get_if<RecordValue>(&receiver->data)) {
                        // Only where the type's name is written: `m.label` on a
                        // variable holding a fieldless record is a call on it.
                        if (rec->fields.empty() && ast::writtenModulePath(*node.receiver)) {
                            isNamespaceCall = true;
                            namespaceName = rec->typeName;
                        }
                    } else if (auto* var = std::get_if<VariantValue>(&receiver->data)) {
                        // An ADT variant whose tag names a registered module is
                        // the variant clobbering the module's env binding (e.g.
                        // `Http` is both a `Feature` variant and a module) —
                        // `Http.get(...)` must dispatch to the module, not UFCS
                        // on the variant value. Bare-value uses (pattern match,
                        // passing `Http` to a function) are unaffected: they never
                        // reach this dot call path. Only where the name is
                        // written: `kept.show` on a variable holding `Math` is
                        // a call on the value.
                        if (!receiverIsValue && var->args.empty() &&
                            std::holds_alternative<ast::UpperIdentifier>(node.receiver->kind) &&
                            m_moduleRegistry.count(var->tag)) {
                            isNamespaceCall = true;
                            namespaceName = var->tag;
                        }
                    }
                }
                if (isNamespaceCall) {
                    // Namespace call: Stream.from(...), Math.PI, File.read(...), etc.
                    std::vector<ValuePtr> args;
                    for (const auto& arg : node.args) {
                        args.push_back(showErasedArgument(
                            expr, args.size(), arg.get(), arg ? eval(*arg) : Value::none()));
                    }
                    NamedArgs namedArgs;
                    for (const auto& [name, val] : node.namedArgs) {
                        namedArgs.push_back({name, val ? eval(*val) : Value::none()});
                    }
                    if (node.block) {
                        args.push_back(eval(**node.block));
                    }
                    // Prefer the mangled "Namespace.name" name (e.g. "IO.putLine")
                    // so namespaced builtins can't collide with unrelated plain-name
                    // globals. Falls back to the plain name for namespaces that were
                    // registered without a mangled prefix (e.g. Stream.from).
                    // The module function the checker selected, whatever name the
                    // namespace is written by (`Roles.describe` for `Grants.Roles`,
                    // where a record `Roles` also exists).
                    if (const auto decided = decidedModuleFunction(expr, node); !decided.empty()) {
                        return callFunction(
                            decided, std::move(args), std::move(namedArgs), expr.location);
                    }
                    // A module only named so far as the parent of one that
                    // loaded (`Net`, after `using Net.Socket`) runs its own
                    // file now, or `Net.UDP` found no constructor of its own.
                    if (const auto it = m_moduleRegistry.find(namespaceName);
                        it != m_moduleRegistry.end() && it->second.parentOnly) {
                        namespaceName =
                            ensureModuleLoaded(namespaceName, expr.location, m_currentModule);
                    }
                    std::string dispatchName = node.name;
                    const auto mangled = kex::mangle::qualify(namespaceName, node.name);
                    if (auto target = m_env->get(mangled)) {
                        if (node.args.empty() && node.namedArgs.empty() && !node.block &&
                            !std::holds_alternative<FunctionValue>(target->data)) {
                            return target;
                        }
                        if (node.args.empty() && node.namedArgs.empty() && !node.block &&
                            std::holds_alternative<ModuleValue>(target->data)) {
                            return target;
                        }
                        if (std::holds_alternative<RecordValue>(target->data)) {
                            const auto& recName = std::get<RecordValue>(target->data).typeName;
                            std::unordered_map<std::string, ValuePtr> fields;
                            if (node.block) {
                                auto blockVal = eval(**node.block);
                                if (auto* mv = std::get_if<MapValue>(&blockVal->data)) {
                                    for (const auto& [k, v] : mv->entries) {
                                        if (auto* sv = std::get_if<StringValue>(&k->data)) {
                                            fields[sv->value] = v;
                                        } else if (auto* av = std::get_if<AtomValue>(&k->data)) {
                                            fields[av->name] = v;
                                        }
                                    }
                                }
                            }
                            for (const auto& [name, val] : node.namedArgs) {
                                fields[name] = val ? eval(*val) : Value::none();
                            }
                            auto defIt = m_recordDefs.find(mangled);
                            if (defIt == m_recordDefs.end()) {
                                defIt = m_recordDefs.find(recName);
                            }
                            if (defIt != m_recordDefs.end()) {
                                for (const auto& field : defIt->second->fields) {
                                    if (fields.count(field.name)) {
                                        continue;
                                    }
                                    if (field.defaultValue && *field.defaultValue) {
                                        fields[field.name] =
                                            evalFieldDefault(recName, **field.defaultValue);
                                    }
                                }
                            }
                            return Value::record(recName, std::move(fields));
                        }
                        dispatchName = mangled;
                    }
                    // An unknown namespace must not fall back to a global of the
                    // same function name: `Maths.sqrt(4.0)` quietly became
                    // `sqrt(4.0)` here and returned 2.0, while BEAM rejected it —
                    // a typo that ran fine in one backend and broke in the other.
                    if (dispatchName == node.name) {
                        const bool knownNamespace = m_moduleRegistry.count(namespaceName) > 0 ||
                                                    m_recordDefs.count(namespaceName) > 0 ||
                                                    m_variantParent.count(namespaceName) > 0 ||
                                                    knownModuleValue(namespaceName);
                        if (!knownNamespace) {
                            throw RuntimeError(
                                "undefined function: " + namespaceName + "." + node.name,
                                expr.location);
                        }
                    }
                    // Report WHERE the name was looked for: `Missing.thing`, not
                    // a bare `thing`, so a mistyped namespace says so. BEAM words
                    // it the same way.
                    try {
                        return callFunction(
                            dispatchName, std::move(args), std::move(namedArgs), expr.location);
                    } catch (const RuntimeError& error) {
                        const std::string undefined =
                            "undefined function: " + sourceName(dispatchName);
                        if (std::string(error.what()).find(undefined) == std::string::npos) {
                            throw;
                        }
                        throw RuntimeError(
                            "undefined function: " + namespaceName + "." + node.name,
                            expr.location);
                    }
                }

                // Field access on records: receiver.field (no args, no parens)
                if (node.args.empty() && !node.block && !node.mutating) {
                    if (auto* rec = std::get_if<RecordValue>(&receiver->data)) {
                        auto it = rec->fields.find(node.name);
                        if (it != rec->fields.end()) {
                            return it->second;
                        }
                    }
                }

                std::vector<ValuePtr> args;
                args.push_back(receiver); // UFCS: receiver is first arg
                for (const auto& arg : node.args) {
                    args.push_back(showErasedArgument(
                        expr, args.size(), arg.get(), arg ? eval(*arg) : Value::none()));
                }
                if (node.block) {
                    args.push_back(eval(**node.block));
                }

                NamedArgs namedArgs;
                for (const auto& [name, val] : node.namedArgs) {
                    namedArgs.push_back({name, val ? eval(*val) : Value::none()});
                }

                if (const auto& target = m_programs.targetOf(node);
                    target.kind == hir::TargetKind::Hidden) {
                    auto message =
                        "undefined function: " + node.name + " for " + receiver->typeName();
                    if (!target.owner.empty() && !node.namedArgs.empty()) {
                        message += " — `" + target.owner + "` defines a matching `" + node.name +
                                   "`; add `using " + target.owner + "`";
                    }
                    throw RuntimeError(message, expr.location);
                }

                // A function of the trait a parameter is typed by, as the checker
                // decided it (`TraitFunction`): through the dictionary its caller
                // supplied.
                if (const auto* identifier = std::get_if<ast::Identifier>(&node.receiver->kind);
                    identifier &&
                    m_programs.targetOf(node).kind == hir::TargetKind::TraitFunction) {
                    auto dictionary = m_env->get(
                        "__trait_dictionary__" + kex::mangle::qualify(identifier->name, node.name));
                    if (dictionary) {
                        auto* function = std::get_if<FunctionValue>(&dictionary->data);
                        if (function && function->native) {
                            return function->native(std::move(args));
                        }
                    }
                }

                // A record field holding a function, called, as the checker
                // decided it (`FieldRead` with arguments): the field's function,
                // before any function sharing its name, which would take the
                // record through UFCS (kexhq/kex#1326). UFCS put the receiver at
                // args[0]; the field's function takes only what follows.
                if (receiver && !node.args.empty() &&
                    m_programs.targetOf(node).kind == hir::TargetKind::FieldRead) {
                    if (auto* record = std::get_if<RecordValue>(&receiver->data)) {
                        if (auto field = record->fields.find(node.name);
                            field != record->fields.end() && field->second) {
                            if (auto* function = std::get_if<FunctionValue>(&field->second->data);
                                function && function->native) {
                                return function->native(
                                    std::vector<ValuePtr>(args.begin() + 1, args.end()));
                            }
                        }
                    }
                }

                // The function the checker decided the call reaches, as the walker
                // binds it (decidedFunction); otherwise the value decides, by its
                // run-time type.
                std::string specificFunction = decidedFunction(expr, node);
                // Labels the run-time types cannot see: `42.to(String, style:
                // s)` reached the prelude's free `to(value, t)` by its two
                // positional values, then failed on `style:`. The clause the
                // checker selected is the one that declares the label, so the
                // function defined from it answers.
                if (specificFunction.empty() && !namedArgs.empty()) {
                    specificFunction = labelledFunctionOwner(expr, node.name, args, namedArgs);
                }
                // Chosen for every type value (`make Type<T>`): one with its own
                // function runs that.
                if (specificFunction == kex::mangle::qualify(kex::names::kTypeRecord, node.name)) {
                    if (const auto owner = typeValueOwnerOf(receiver, node.name); !owner.empty()) {
                        specificFunction = kex::mangle::qualify(owner, node.name);
                    }
                }
                if (specificFunction.empty()) {
                    specificFunction = resolveFunctionName(receiver, node.name, &args);
                }

                auto mangledName = std::move(specificFunction);

                // For mutating calls, reassign back
                if (node.mutating) {
                    auto* ident = std::get_if<ast::Identifier>(&node.receiver->kind);
                    if (!ident) {
                        throw RuntimeError(
                            "'!' requires a variable binding as the receiver", expr.location);
                    }
                    if (!m_env->has(ident->name)) {
                        throw RuntimeError("undefined variable: " + ident->name, expr.location);
                    }
                    if (!m_env->isMutable(ident->name)) {
                        throw RuntimeError(
                            "cannot use '!' on immutable binding: " + ident->name, expr.location);
                    }
                    auto result = callFunction(mangledName, args, namedArgs, expr.location);
                    m_env->set(ident->name, result);
                    return result;
                }

                // A dot call that resolves to nothing should say so as a
                // FUNCTION — `d.iso` where `d` is a Result reads as "no `iso` for a
                // Result", not as a missing global. The BEAM dispatcher's
                // fallback clause words it identically.
                // A record field may hold a function, and `d.fetch(url)` should
                // call it. A call the checker decided as the field's was made
                // above; this is the fallback for a receiver whose type it did not
                // know, consulted only when nothing answered the name, which
                // matches the field/function rule spec/record_field_function_collision.kex
                // fixes for READS (kexhq/kex#176). `args` is moved into callFunction below, so
                // copy it first, and only when such a field actually exists.
                const FunctionValue* callableField = nullptr;
                if (receiver) {
                    if (auto* record = std::get_if<RecordValue>(&receiver->data)) {
                        auto field = record->fields.find(node.name);
                        if (field != record->fields.end() && field->second) {
                            callableField = std::get_if<FunctionValue>(&field->second->data);
                        }
                    }
                }
                // UFCS put the receiver at args[0]; a field's function is a
                // plain value, not a function, so it takes only the explicit
                // arguments.
                std::vector<ValuePtr> fieldArgs;
                if (callableField && !args.empty()) {
                    fieldArgs.assign(args.begin() + 1, args.end());
                }

                // Nothing answers the name for this value: not a sibling of the
                // `make` block the call is written in, which `callFunction` would
                // find by the bare name (`.pretty` inside Box's `pretty`, on a
                // String item, called Box's own `pretty` again until the stack ran
                // out). BEAM's dispatcher reports it the same way.
                if (receiver && !isNamespaceCall && !callableField && mangledName == node.name &&
                    !m_env->get(mangledName) && !m_functionDefs.count(mangledName) &&
                    !dispatchTypeName(receiver).empty()) {
                    throw RuntimeError(
                        "undefined function: " + node.name + " for " + receiver->typeName(),
                        expr.location);
                }
                try {
                    return callFunction(
                        mangledName, std::move(args), std::move(namedArgs), expr.location);
                } catch (const RuntimeError& error) {
                    const std::string undefined = "undefined function: " + sourceName(mangledName);
                    if (std::string(error.what()).find(undefined) == std::string::npos) {
                        throw;
                    }
                    // Say WHERE the name was looked for. A namespace call names
                    // the namespace (`Missing.thing`, which is what BEAM
                    // reports); a value receiver names its type instead.
                    if (isNamespaceCall) {
                        std::string qualified;
                        if (node.receiver) {
                            if (auto* uid =
                                    std::get_if<ast::UpperIdentifier>(&node.receiver->kind)) {
                                qualified = uid->name + "." + node.name;
                            }
                        }
                        if (qualified.empty()) {
                            throw;
                        }
                        throw RuntimeError("undefined function: " + qualified, expr.location);
                    }
                    if (callableField && callableField->native) {
                        return callableField->native(std::move(fieldArgs));
                    }
                    if (!receiver) {
                        throw;
                    }
                    throw RuntimeError(
                        "undefined function: " + sourceName(mangledName) + " for " +
                            receiver->typeName(),
                        expr.location);
                }
            } else if constexpr (std::is_same_v<T, ast::ListExpr>) {
                std::vector<ValuePtr> elements;
                for (const auto& elem : node.elements) {
                    if (elem) {
                        if (auto* spread = std::get_if<ast::SpreadExpr>(&elem->kind)) {
                            auto val = eval(*spread->inner);
                            if (auto* list = std::get_if<ListValue>(&val->data)) {
                                elements.insert(
                                    elements.end(), list->elements.begin(), list->elements.end());
                            } else {
                                elements.push_back(val);
                            }
                        } else {
                            elements.push_back(eval(*elem));
                        }
                    } else {
                        elements.push_back(Value::none());
                    }
                }
                if (node.rest) {
                    auto tailVal = eval(**node.rest);
                    if (auto* tailList = std::get_if<ListValue>(&tailVal->data)) {
                        // `[a, b | rest]` is `[a | [b | rest]]`: consed onto
                        // `rest` from the last head back, sharing its buffer
                        // rather than copying it (list_elements.hxx).
                        auto result = tailList->elements;
                        for (auto it = elements.rbegin(); it != elements.rend(); ++it) {
                            result = result.cons(std::move(*it));
                        }
                        return Value::sharedList(std::move(result));
                    }
                    elements.push_back(tailVal);
                }
                return Value::list(std::move(elements));
            } else if constexpr (std::is_same_v<T, ast::TupleExpr>) {
                if (node.elements.empty()) {
                    return Value::unit();
                }
                std::vector<ValuePtr> elements;
                for (const auto& elem : node.elements) {
                    elements.push_back(elem ? eval(*elem) : Value::none());
                }
                return Value::tuple(std::move(elements));
            } else if constexpr (std::is_same_v<T, ast::MapExpr>) {
                auto map = std::make_shared<Value>();
                std::vector<std::pair<ValuePtr, ValuePtr>> entries;
                // Later entries win, so a key written after a spread overrides the
                // one it brought in — and a spread overrides what came before it.
                auto put = [&entries](const ValuePtr& key, const ValuePtr& val) {
                    for (auto& [existing, slot] : entries) {
                        if (valuesEqual(existing, key)) {
                            slot = val;
                            return;
                        }
                    }
                    entries.push_back({key, val});
                };
                for (const auto& entry : node.entries) {
                    if (entry.spread) {
                        auto source = entry.value ? eval(*entry.value) : Value::none();
                        if (auto* other = std::get_if<MapValue>(&source->data)) {
                            for (const auto& [key, val] : other->entries) {
                                put(key, val);
                            }
                        } else {
                            throw RuntimeError(
                                "cannot spread " + source->typeName() + " into a map",
                                entry.value ? entry.value->location : expr.location);
                        }
                        continue;
                    }
                    auto key = entry.key ? eval(*entry.key) : Value::none();
                    auto val = entry.value ? eval(*entry.value) : Value::none();
                    put(key, val);
                }
                map->data = MapValue{std::move(entries)};
                return map;
            } else if constexpr (std::is_same_v<T, ast::RangeExpr>) {
                auto start = node.start ? eval(*node.start) : Value::integer(0);
                auto end = node.end ? eval(*node.end) : Value::integer(0);
                auto* s = std::get_if<IntValue>(&start->data);
                auto* e = std::get_if<IntValue>(&end->data);
                if (s && e) {
                    auto range = std::make_shared<Value>();
                    range->data = RangeValue{s->value, e->value, false};
                    return range;
                }
                auto* sc = std::get_if<CharValue>(&start->data);
                auto* ec = std::get_if<CharValue>(&end->data);
                if (sc && ec) {
                    auto range = std::make_shared<Value>();
                    range->data = RangeValue{
                        static_cast<int64_t>(sc->value), static_cast<int64_t>(ec->value), true};
                    return range;
                }
                auto range = std::make_shared<Value>();
                range->data = RangeValue{0, 0, false, start, end};
                return range;
            } else if constexpr (std::is_same_v<T, ast::IfExpr>) {
                // Without an `else` it has no value, whichever branch runs.
                const auto valued = [&](ValuePtr value) {
                    return node.elseBody ? value : Value::unit();
                };
                if (node.letPattern) {
                    // `if let Pattern = expr` — match the scrutinee against the
                    // pattern; run thenBody with bindings in scope if it matches.
                    auto scrutinee = node.condition ? eval(*node.condition) : Value::none();
                    pushEnv();
                    ValuePtr result = Value::none();
                    bool matched = false;
                    // Popped on the way out of a `return`, `.try` or error too.
                    // Left pushed, the caller's own popEnv removed the wrong
                    // scope, and every later lookup ran one level off — a later
                    // `return` there named this dead call and escaped to `main`
                    // (JSON.stringify(Just(x)) ended the program; kexhq/kex#408).
                    try {
                        matched = matchPattern(*node.letPattern, scrutinee);
                        if (matched) {
                            result = evalBody(node.thenBody);
                        }
                    } catch (...) {
                        popEnv();
                        throw;
                    }
                    popEnv();
                    if (matched) {
                        return valued(std::move(result));
                    }
                    // A miss goes on to the `elif`s and the `else` below.
                } else {
                    auto cond = node.condition ? eval(*node.condition) : Value::boolean(false);
                    if (cond->isTrue()) {
                        return valued(evalScopedBody(node.thenBody));
                    }
                }
                for (const auto& [elifCond, elifBody] : node.elifs) {
                    auto ec = elifCond ? eval(*elifCond) : Value::boolean(false);
                    if (ec->isTrue()) {
                        return valued(evalScopedBody(elifBody));
                    }
                }
                if (node.elseBody) {
                    return evalScopedBody(*node.elseBody);
                }
                return Value::unit();
            } else if constexpr (std::is_same_v<T, ast::MatchExpr>) {
                auto subject = node.subject ? eval(*node.subject) : Value::none();
                for (const auto& clause : node.clauses) {
                    pushEnv();
                    if (node.subjectBinding) {
                        m_env->define(*node.subjectBinding, subject);
                    }
                    // Everything below must pop this scope before returning OR
                    // propagating an exception. Without the try/catch, a clause
                    // body containing `return` (extremely common — e.g. `_ ->
                    // return p`) would throw past the popEnv() below, leaking
                    // this scope permanently: m_env would stay one level too
                    // deep for the rest of the enclosing function call, and
                    // anything that function defined locally (e.g. `var p =
                    // this` in a helper called from a caller's loop) would
                    // become invisible/shadowed to the caller afterward —
                    // silently corrupting unrelated variables with the same
                    // name in the caller, or causing infinite loops.
                    try {
                        bool matched = false;
                        for (const auto& pat : clause.patterns) {
                            if (matchPattern(*pat, subject)) {
                                matched = true;
                                break;
                            }
                        }
                        if (matched) {
                            if (clause.guard && *clause.guard) {
                                auto guardVal = eval(**clause.guard);
                                if (!guardVal->isTrue()) {
                                    popEnv();
                                    continue;
                                }
                            }
                            auto result = clause.body ? eval(*clause.body) : Value::none();
                            popEnv();
                            return result;
                        }
                    } catch (...) {
                        popEnv();
                        throw;
                    }
                    popEnv();
                }
                // No clause matched: BEAM raises `{case_clause, subject}` here,
                // so the walker must raise too — a match with no matching
                // clause is a bug, not a value (it previously returned None).
                throw RuntimeError("no matching clause for " + subject->inspect(), expr.location);
            } else if constexpr (std::is_same_v<T, ast::ReturnExpr>) {
                // `return EXPR if COND` parses as ReturnExpr(TrailingIf(EXPR,
                // COND)) — i.e. the `if` must gate whether the return happens at
                // all, not just what value it carries. Without this special
                // case, ReturnExpr unconditionally throws even when COND is
                // false (just throwing None), short-circuiting the function
                // unconditionally — breaking idioms like
                // `return Error(...) if invalid?` used throughout Result-style
                // error handling.
                if (node.value) {
                    if (auto* trailing = std::get_if<ast::TrailingIf>(&node.value->kind)) {
                        auto cond = trailing->condition ? eval(*trailing->condition)
                                                        : Value::boolean(false);
                        if (!cond->isTrue()) {
                            return Value::none();
                        }
                        auto value = trailing->expr ? eval(*trailing->expr) : Value::none();
                        throw ReturnException(value, m_env->returnFrame());
                    }
                }
                auto value = node.value ? eval(*node.value) : Value::none();
                throw ReturnException(value, m_env->returnFrame());
            } else if constexpr (std::is_same_v<T, ast::Lambda>) {
                auto lambda = std::make_shared<Value>();
                // A block works on a copy of the `var`s it reads, as it does on
                // BEAM: an assignment after it is made is not what it sees
                // (kexhq/kex#1376). One it assigns stays shared, so a block a
                // statement passes straight to a call carries it back out.
                auto capturedEnv = m_env;
                if (const auto visible = m_env->visibleMutableBindings(); !visible.empty()) {
                    const auto assigned = assignedNames(node.body);
                    for (const auto& [name, value] : visible) {
                        if (assigned.contains(name)) {
                            continue;
                        }
                        if (capturedEnv == m_env) {
                            capturedEnv = std::make_shared<Environment>(m_env);
                        }
                        capturedEnv->define(name, value);
                    }
                }
                const auto* bodyPtr = &node.body;
                std::vector<std::string> paramNames;
                for (const auto& p : node.params) {
                    paramNames.push_back(p.name);
                }

                const ast::RescueBlock* rescuePtr = node.rescue ? &*node.rescue : nullptr;
                const bool collection = node.collection;
                const bool namedFunction = node.namedFunction;
                auto capturedCapabilities = m_capabilityBindings;
                auto collectionDepth = std::make_shared<int>(0);
                // The module the block is written in. A module's function that
                // calls it must not lend it its own names: `Box.call { |s|
                // s.to(Integer) }` reached Box's `to` from inside Box.call.
                auto capturedModule = m_currentModule;
                lambda->data = FunctionValue{
                    "<lambda>",
                    [this, bodyPtr, paramNames, capturedEnv, rescuePtr, collection, namedFunction,
                     collectionDepth, capturedCapabilities,
                     capturedModule](std::vector<ValuePtr> args) -> ValuePtr {
                        CapabilityScope capabilityScope{m_capabilityBindings, capturedCapabilities};
                        struct ModuleScopeGuard {
                            std::string& current;
                            std::string saved;
                            ~ModuleScopeGuard() {
                                current = std::move(saved);
                            }
                        } moduleGuard{m_currentModule, m_currentModule};
                        m_currentModule = capturedModule;
                        auto prevEnv = m_env;
                        m_env = std::make_shared<Environment>(capturedEnv);
                        // A named local function (`let f(x) do ... end` in a
                        // body) is a function: its `return` leaves it, so it is a
                        // frame of its own. A block is not, and passes a `return`
                        // on to the function it was written in (see below).
                        std::shared_ptr<bool> ownFrame;
                        if (namedFunction) {
                            ownFrame = std::make_shared<bool>(true);
                            m_env->setReturnFrame(ownFrame);
                        }
                        struct FrameGuard {
                            std::shared_ptr<bool> frame;
                            ~FrameGuard() {
                                if (frame) {
                                    *frame = false;
                                }
                            }
                        } frameGuard{ownFrame};
                        // If the lambda expects multiple params but receives a single
                        // tuple, auto-spread it so `list.each do |a, b|` works on
                        // a list of pairs without breaking `each do |pair|`.
                        if (paramNames.size() > 1 && args.size() == 1) {
                            if (auto* tv = std::get_if<TupleValue>(&args[0]->data)) {
                                if (tv->elements.size() == paramNames.size()) {
                                    // Copied out first: `args[0]` owns the tuple, and
                                    // replacing `args` frees one nothing else holds
                                    // (`g((1, 2))`) while it is still being read.
                                    auto elements = tv->elements;
                                    args = std::move(elements);
                                }
                            }
                        }
                        for (size_t i = 0; i < paramNames.size() && i < args.size(); i++) {
                            m_env->define(paramNames[i], args[i]);
                        }
                        ValuePtr result;
                        const auto bodyScope = faultScope();
                        // catch(...) so a RuntimeError propagating through this
                        // lambda (e.g. a failed `assert` caught higher up by
                        // `it`) still restores m_env before unwinding further —
                        // same reasoning as the MatchExpr/function-clause guards.
                        try {
                            if (collection || *collectionDepth > 0) {
                                std::vector<ValuePtr> values;
                                for (const auto& item : *bodyPtr) {
                                    if (!item) {
                                        continue;
                                    }
                                    if (const auto* spread =
                                            std::get_if<ast::SpreadExpr>(&item->kind)) {
                                        auto value = eval(*spread->inner);
                                        auto* list = std::get_if<ListValue>(&value->data);
                                        if (!list) {
                                            throw RuntimeError(
                                                "collection-block spread expects a list",
                                                item->location);
                                        }
                                        values.insert(
                                            values.end(), list->elements.begin(),
                                            list->elements.end());
                                        continue;
                                    }
                                    if (const auto* guarded =
                                            std::get_if<ast::TrailingIf>(&item->kind)) {
                                        auto condition = eval(*guarded->condition);
                                        if (condition->isTrue()) {
                                            values.push_back(eval(*guarded->expr));
                                        }
                                        continue;
                                    }
                                    values.push_back(eval(*item));
                                }
                                result = Value::list(std::move(values));
                            } else {
                                result = evalBody(*bodyPtr);
                            }
                        } catch (const ProgramError& fault) {
                            if (!rescuePtr || !rescuableFault(fault)) {
                                m_env = prevEnv;
                                throw;
                            }
                            try {
                                result = evalRescue(*rescuePtr, rescuedFault(fault, bodyScope), {});
                            } catch (ReturnException& ret) {
                                if (!(ownFrame && ret.targets(ownFrame)) &&
                                    ret.passesThroughBlock()) {
                                    m_env = prevEnv;
                                    throw;
                                }
                                result = ret.value();
                            }
                        } catch (TryException& e) {
                            if (rescuePtr) {
                                try {
                                    result = evalRescue(*rescuePtr, e.error(), {});
                                } catch (ReturnException& ret) {
                                    if (!(ownFrame && ret.targets(ownFrame)) &&
                                        ret.passesThroughBlock()) {
                                        m_env = prevEnv;
                                        throw;
                                    }
                                    result = ret.value();
                                }
                            } else {
                                // A lambda IS a function, so the same rule applies
                                // as at a named function's boundary: an unrescued
                                // `.try` failure makes THIS call's result
                                // `Error(e)` rather than unwinding past it.
                                // Rethrowing let the error escape the HOF that
                                // called the block — `["x"].map { |v| f(v).try }`
                                // produced a bare `Error(...)` instead of a list
                                // containing one, and blew past `each` entirely.
                                m_env = prevEnv;
                                return tryFailureResult(e.error());
                            }
                        } catch (ReturnException& ret) {
                            // `return` in a block leaves the function the block
                            // was written in, Ruby-style (kexhq/kex#408): let it
                            // through while that call is still running. A block
                            // called after its function returned (a stored
                            // handler) has nothing to leave but itself.
                            if (!(ownFrame && ret.targets(ownFrame)) && ret.passesThroughBlock()) {
                                m_env = prevEnv;
                                throw;
                            }
                            result = ret.value();
                        } catch (...) {
                            m_env = prevEnv;
                            throw;
                        }
                        m_env = prevEnv;
                        return result;
                    },
                    static_cast<int>(paramNames.size()), collectionDepth};
                return lambda;
            } else if constexpr (std::is_same_v<T, ast::TrailingIf>) {
                auto cond = node.condition ? eval(*node.condition) : Value::boolean(false);
                if (cond->isTrue() && node.expr) {
                    eval(*node.expr);
                }
                return Value::unit();
            } else if constexpr (std::is_same_v<T, ast::ThenElseExpr>) {
                auto cond = node.condition ? eval(*node.condition) : Value::boolean(false);
                if (cond->isTrue()) {
                    return node.thenExpr ? eval(*node.thenExpr) : Value::none();
                }
                return node.elseExpr ? eval(*node.elseExpr) : Value::none();
            } else if constexpr (std::is_same_v<T, ast::RecordConstruction>) {
                std::string typeName;
                ValuePtr receiver;
                if (node.typeName == "This" || node.typeName == "New") {
                    receiver = m_env->get("this");
                    auto* record = receiver ? std::get_if<RecordValue>(&receiver->data) : nullptr;
                    if (!record) {
                        throw RuntimeError(
                            "`" + node.typeName + "` requires a record receiver", expr.location);
                    }
                    typeName = record->typeName;
                } else {
                    // The record the checker found the construction builds,
                    // which follows a type alias (kexhq/kex#891) or a distinct
                    // type to its record; the written name only resolves a
                    // record of that name.
                    typeName = importedRecord(expr, node.typeName);
                    if (typeName.empty()) {
                        const auto checked = m_programs.recordOf(expr);
                        typeName = m_recordDefs.count(checked)
                                       ? checked
                                       : resolveRecordTypeName(node.typeName);
                    }
                    // A `Mock.*` stand-in is test-only like the mock functions are
                    // (issue #144): building one is where a program starts to
                    // lie about the world, so that is where the grant is checked.
                    // `This`/`New` above are a stand-in copying itself, which
                    // needed the grant to exist in the first place.
                    if (typeName.rfind("Mock.", 0) == 0) {
                        requireMocksAllowed(typeName);
                    }
                }
                std::unordered_map<std::string, ValuePtr> fields;
                if (node.typeName == "New") {
                    fields = std::get<RecordValue>(receiver->data).fields;
                }
                for (const auto& entry : node.fields) {
                    auto value = entry.value ? eval(*entry.value) : Value::none();
                    if (entry.spread) {
                        auto* spread = std::get_if<RecordValue>(&value->data);
                        if (!spread || spread->typeName != typeName) {
                            throw RuntimeError(
                                "cannot spread " + value->typeName() + " into record " + typeName,
                                expr.location);
                        }
                        for (const auto& [name, field] : spread->fields) {
                            fields[name] = field;
                        }
                    } else {
                        fields[entry.name] = value;
                    }
                }
                // A qualified type from an opt-in module may not be loaded yet:
                // the declaration alone is enough to name it, and that came from
                // the interface. Its field DEFAULTS and its `make` block live in
                // the source, so without loading, `Parsing.Input { input: "ab" }`
                // came out missing `pos` and answered no functions at all — unless
                // the file happened to say `using Parsing` (kexhq/kex#143).
                if (auto dot = typeName.rfind('.');
                    dot != std::string::npos && !m_recordDefs.count(typeName)) {
                    const auto owner = typeName.substr(0, dot);
                    if (!m_moduleRegistry.contains(owner) && !m_loadingModules.count(owner)) {
                        try {
                            ensureModuleLoaded(owner, expr.location, "");
                        } catch (const RuntimeError&) {
                            // Not a module that can be found — leave the
                            // construction to report whatever is actually wrong.
                        }
                    }
                }
                // Apply declared field defaults (e.g. `pos : Int = 0`) for any
                // field this construction didn't specify explicitly.
                auto defIt = m_recordDefs.find(typeName);
                if (defIt != m_recordDefs.end()) {
                    for (const auto& field : defIt->second->fields) {
                        if (fields.count(field.name)) {
                            continue;
                        }
                        if (field.defaultValue && *field.defaultValue) {
                            fields[field.name] = evalFieldDefault(typeName, **field.defaultValue);
                        } else {
                            fields[field.name] = Value::none();
                        }
                    }
                }
                return Value::record(typeName, std::move(fields));
            } else if constexpr (std::is_same_v<T, ast::ShorthandLambda>) {
                return eval(*node.lambda);
            } else if constexpr (std::is_same_v<T, ast::BlockExpr>) {
                return evalBody(node.body);
            } else if constexpr (std::is_same_v<T, ast::CurryPlaceholder>) {
                throw RuntimeError(
                    "CurryPlaceholder evaluated outside curry context", expr.location);
            } else if constexpr (std::is_same_v<T, ast::CurryExpr>) {
                // `~slot(args)` naming an `async slot`, in a slot or hook: the
                // slot's message, as data.
                if (!node.isOperator && node.module.empty() && node.argGroups.size() <= 1 &&
                    m_castSlots.contains(node.name) && m_env->get("self")) {
                    std::vector<ValuePtr> slotArgs;
                    if (!node.argGroups.empty()) {
                        for (const auto& arg : node.argGroups.front()) {
                            slotArgs.push_back(arg ? eval(*arg) : Value::none());
                        }
                    }
                    return Value::record(
                        "SlotMessage", {{"function", Value::string(node.name)},
                                        {"args", Value::list(std::move(slotArgs))}});
                }
                // `~Optional.wrap`: Monad's `wrap`, a requirement with no
                // receiver, which no module binds. The checker decided the call
                // it stands for, `Optional.wrap(__capture1)` (kexhq/kex#909):
                // the capture is a function making that call.
                if (const auto* decided =
                        !node.isOperator && node.argGroups.empty() && !node.module.empty()
                            ? m_programs.captureCallOf(expr)
                            : nullptr) {
                    const auto& call = std::get<ast::DotCall>(decided->kind);
                    const auto* receiver = std::get_if<ast::Identifier>(&call.receiver->kind);
                    if (!receiver || receiver->name != "__capture") {
                        std::vector<std::string> names;
                        for (const auto& argument : call.args) {
                            names.push_back(std::get<ast::Identifier>(argument->kind).name);
                        }
                        auto capturedEnv = m_env;
                        auto capturedCapabilities = m_capabilityBindings;
                        auto capturedModule = m_currentModule;
                        auto function = std::make_shared<Value>();
                        function->data = FunctionValue{
                            "~" + node.module + "." + node.name,
                            [this, decided, names, capturedEnv, capturedCapabilities,
                             capturedModule](std::vector<ValuePtr> args) -> ValuePtr {
                                CapabilityScope capabilityScope{
                                    m_capabilityBindings, capturedCapabilities};
                                struct Restore {
                                    Evaluator& evaluator;
                                    std::shared_ptr<Environment> env;
                                    std::string module;
                                    ~Restore() {
                                        evaluator.m_env = std::move(env);
                                        evaluator.m_currentModule = std::move(module);
                                    }
                                } restore{*this, m_env, m_currentModule};
                                m_currentModule = capturedModule;
                                m_env = std::make_shared<Environment>(capturedEnv);
                                for (std::size_t i = 0; i < names.size() && i < args.size(); ++i) {
                                    m_env->define(names[i], args[i]);
                                }
                                return eval(*decided);
                            }};
                        return locatedCapture(std::move(function), expr);
                    }
                }
                // `~startsWith?(s)` / `~s.startsWith?`: a function of a
                // receiver with arguments written, which no binding of the
                // name answers ("'this' used outside of a make function"). The
                // checker decided the call it stands for, the first argument
                // its receiver (`__capture.startsWith?(__capture1)`): each name
                // is a position, a written argument bound now, a `_` and every
                // position after the written ones the function's parameters.
                // Through the type it is a function of, too
                // (`~String.startsWith?("ab")`), the only qualified capture
                // with arguments the checker decides a call for.
                if (const auto* decided = !node.isOperator && !node.argGroups.empty() &&
                                                  (!node.module.empty() || !m_env->get(node.name))
                                              ? m_programs.captureCallOf(expr)
                                              : nullptr) {
                    const auto& call = std::get<ast::DotCall>(decided->kind);
                    std::vector<const ast::Expr*> positions;
                    for (const auto& group : node.argGroups) {
                        for (const auto& argExpr : group) {
                            positions.push_back(argExpr.get());
                        }
                    }
                    std::vector<std::string> names{
                        std::get<ast::Identifier>(call.receiver->kind).name};
                    for (const auto& argument : call.args) {
                        names.push_back(std::get<ast::Identifier>(argument->kind).name);
                    }
                    auto capturedEnv = std::make_shared<Environment>(m_env);
                    std::vector<std::string> open;
                    for (std::size_t i = 0; i < names.size(); ++i) {
                        if (i < positions.size() &&
                            !std::holds_alternative<ast::CurryPlaceholder>(positions[i]->kind)) {
                            capturedEnv->define(names[i], eval(*positions[i]));
                        } else {
                            open.push_back(names[i]);
                        }
                    }
                    const auto run =
                        [this, decided](const std::shared_ptr<Environment>& env) -> ValuePtr {
                        struct Restore {
                            Evaluator& evaluator;
                            std::shared_ptr<Environment> env;
                            ~Restore() {
                                evaluator.m_env = std::move(env);
                            }
                        } restore{*this, m_env};
                        m_env = env;
                        return eval(*decided);
                    };
                    if (open.empty()) {
                        return run(capturedEnv);
                    }
                    auto capturedCapabilities = m_capabilityBindings;
                    auto function = std::make_shared<Value>();
                    function->data = FunctionValue{
                        "~" + node.name,
                        [this, run, open, capturedEnv,
                         capturedCapabilities](std::vector<ValuePtr> args) -> ValuePtr {
                            CapabilityScope capabilityScope{
                                m_capabilityBindings, capturedCapabilities};
                            auto env = std::make_shared<Environment>(capturedEnv);
                            for (std::size_t i = 0; i < open.size() && i < args.size(); ++i) {
                                env->define(open[i], args[i]);
                            }
                            return run(env);
                        }};
                    return locatedCapture(std::move(function), expr);
                }
                struct Slot {
                    bool isOpen;
                    ValuePtr value;
                };
                std::vector<Slot> slots;
                for (const auto& group : node.argGroups) {
                    for (const auto& argExpr : group) {
                        if (std::holds_alternative<ast::CurryPlaceholder>(argExpr->kind)) {
                            slots.push_back({true, nullptr});
                        } else {
                            slots.push_back({false, eval(*argExpr)});
                        }
                    }
                }

                auto fnName = node.name;
                // `~Mod.fn` — resolve to the mangled "Mod.fn" binding that
                // namespace calls use, so callFunction dispatches to the module's
                // function rather than a same-named global.
                std::string defKey = fnName;
                if (!node.module.empty()) {
                    // `~Mod.fn` names the function the checker resolved it to
                    // (`FunctionReference`, owner its qualified name), as BEAM
                    // lowering takes it. The spelling is not that name: under
                    // `using Complex`, `~Complex.from` is `Complex.Complex.from`
                    // (the module's own `module Complex do`), and gluing the
                    // written `Complex` to `from` found nothing (kexhq/kex#1147).
                    const auto& target = m_programs.targetOf(expr);
                    const auto boundOwner = [&]() {
                        return target.kind == hir::TargetKind::FunctionReference &&
                               m_env->get(target.owner);
                    };
                    auto ns = node.module;
                    // Unchecked (`--no-check`), or the owner's module not loaded
                    // yet: the written module, through an alias, loaded if it
                    // must be. `using App.Controllers.Chat, as: Chat` binds
                    // `Chat` to the module, and `~Chat.show` names its function
                    // exactly as `Chat.show(...)` calls it.
                    if (!boundOwner() && !m_moduleRegistry.contains(ns)) {
                        const auto firstDot = ns.find('.');
                        const auto head = ns.substr(0, firstDot);
                        auto bound = m_currentModule.empty()
                                         ? ValuePtr{}
                                         : m_env->get(kex::mangle::qualify(m_currentModule, head));
                        if (!bound) {
                            bound = m_env->get(head);
                        }
                        if (bound) {
                            if (const auto* aliased = std::get_if<ModuleValue>(&bound->data);
                                aliased && aliased->name != head) {
                                ns = aliased->name + (firstDot == std::string::npos
                                                          ? std::string{}
                                                          : ns.substr(firstDot));
                            }
                        }
                    }
                    if (!boundOwner() && !m_moduleRegistry.contains(ns)) {
                        module::Resolver resolver(m_moduleRoots);
                        if (resolver.resolve(ns, m_currentModule)) {
                            ns = ensureModuleLoaded(ns, expr.location, m_currentModule);
                        }
                    }
                    const auto mangled =
                        boundOwner() ? target.owner : kex::mangle::qualify(ns, node.name);
                    if (!m_env->get(mangled)) {
                        throw RuntimeError(
                            "`" + node.module + "." + node.name + "` is not a function",
                            expr.location);
                    }
                    fnName = mangled;
                    defKey = mangled; // defs register under the same mangled name
                } else if (!node.isOperator) {
                    // A bare `~double` inside `module App` names App's function,
                    // as the checker decided it: captured by its bare name, a
                    // call from outside the module found nothing.
                    if (const auto& target = m_programs.targetOf(expr);
                        target.kind == hir::TargetKind::FunctionReference &&
                        target.owner != fnName && m_env->get(target.owner)) {
                        fnName = target.owner;
                        defKey = target.owner;
                    }
                }

                // Determine arity: `!` is unary, other operators binary; user
                // functions from their defs.
                const bool isUnaryOp = node.isOperator && fnName == "!";
                int arity = -1;
                if (node.isOperator) {
                    arity = isUnaryOp ? 1 : 2;
                } else {
                    auto it = m_functionDefs.find(defKey);
                    if (it != m_functionDefs.end() && !it->second.empty()) {
                        const auto& firstDef = *it->second[0];
                        if (!firstDef.clauses.empty()) {
                            arity = static_cast<int>(firstDef.clauses[0].params.size());
                        }
                        // A plain capture of overloads that take different
                        // counts (`Complex.fromPolar(radius, theta)` and `fromPolar(parts)`)
                        // has no one arity: called, it passes on what it is
                        // given and the call picks the overload. The first
                        // one's arity made `~Complex.fromPolar` given a pair a
                        // partial application of `fromPolar(radius, theta)`.
                        const bool mixedArities =
                            std::ranges::any_of(it->second, [&](const auto& def) {
                                return !def->clauses.empty() &&
                                       static_cast<int>(def->clauses[0].params.size()) != arity;
                            });
                        if (node.argGroups.empty() && mixedArities) {
                            arity = -1;
                        }
                    }
                }

                int boundCount = static_cast<int>(slots.size());
                int openCount = 0;
                for (const auto& s : slots) {
                    if (s.isOpen) {
                        openCount++;
                    }
                }

                // Fully applied: an argument group was actually written, no open
                // slots, and we have at least arity args. `~f` with no group is a
                // plain capture and must never be applied here — note that a
                // function's recorded arity can be 0 (the receiver is implicit
                // rather than a declared param), so arity alone can't decide this.
                bool fullyApplied = !node.argGroups.empty() && (openCount == 0) &&
                                    (arity >= 0 ? boundCount >= arity : boundCount > 0);

                if (fullyApplied) {
                    std::vector<ValuePtr> args;
                    for (const auto& s : slots) {
                        args.push_back(s.value);
                    }
                    if (isUnaryOp && args.size() >= 1) {
                        return evalUnaryOp(TokenType::Bang, args[0], expr.location);
                    }
                    if (node.isOperator && args.size() >= 2) {
                        static const std::unordered_map<std::string, TokenType> opToks = {
                            {"+", TokenType::Plus},        {"-", TokenType::Minus},
                            {"*", TokenType::Star},        {"/", TokenType::Slash},
                            {"%", TokenType::Percent},     {"^", TokenType::Caret},
                            {"==", TokenType::EqEq},       {"!=", TokenType::NotEq},
                            {"<", TokenType::LessThan},    {"<=", TokenType::LessEq},
                            {">", TokenType::GreaterThan}, {">=", TokenType::GreaterEq},
                            {"&&", TokenType::AmpAmp},     {"||", TokenType::PipePipe},
                        };
                        auto it2 = opToks.find(fnName);
                        if (it2 != opToks.end()) {
                            return evalBinaryOp(it2->second, args[0], args[1], expr.location);
                        }
                    }
                    return callFunction(fnName, std::move(args), {}, {});
                }

                // Map operator name to TokenType for evalBinaryOp dispatch.
                static const std::unordered_map<std::string, TokenType> opTokens = {
                    {"+", TokenType::Plus},        {"-", TokenType::Minus},
                    {"*", TokenType::Star},        {"/", TokenType::Slash},
                    {"%", TokenType::Percent},     {"^", TokenType::Caret},
                    {"==", TokenType::EqEq},       {"!=", TokenType::NotEq},
                    {"<", TokenType::LessThan},    {"<=", TokenType::LessEq},
                    {">", TokenType::GreaterThan}, {">=", TokenType::GreaterEq},
                    {"&&", TokenType::AmpAmp},     {"||", TokenType::PipePipe},
                };
                auto opIt = opTokens.find(fnName);
                bool isOp = node.isOperator && opIt != opTokens.end();
                TokenType opToken = isOp ? opIt->second : TokenType::Plus;

                // Partial: return a lambda that fills open slots (or appends),
                // then applies (or, still short of arity, partially applies
                // again — makeCurriedCall).
                auto lambda = std::make_shared<Value>();
                auto capturedCapabilities = m_capabilityBindings;
                lambda->data = FunctionValue{
                    "~" + fnName,
                    [this, fnName, slots, isOp, isUnaryOp, opToken, arity, capturedCapabilities,
                     written = LexicalScope{m_env, m_currentModule}](
                        std::vector<ValuePtr> fillArgs) mutable -> ValuePtr {
                        CapabilityScope capabilityScope{m_capabilityBindings, capturedCapabilities};
                        // The name means what it does where the capture is
                        // written: `~f` passed to `map(f)` called itself.
                        WithinScope within{*this, written};
                        std::vector<ValuePtr> finalArgs;
                        size_t fillIdx = 0;
                        for (const auto& s : slots) {
                            if (s.isOpen && fillIdx < fillArgs.size()) {
                                finalArgs.push_back(fillArgs[fillIdx++]);
                            } else if (!s.isOpen) {
                                finalArgs.push_back(s.value);
                            }
                        }
                        while (fillIdx < fillArgs.size()) {
                            finalArgs.push_back(fillArgs[fillIdx++]);
                        }
                        return makeCurriedCall(
                            fnName, arity, isOp, isUnaryOp, opToken, std::move(finalArgs));
                    }};
                return locatedCapture(std::move(lambda), expr);
            } else if constexpr (std::is_same_v<T, ast::LoopExpr>) {
                // `loop\n...end` runs forever — the only ways out are `break`
                // (BreakException), `return` (ReturnException, which unwinds to
                // the enclosing function's call site and is caught there), or
                // an uncaught error. Each iteration gets its own scope so
                // `var`s declared inside the loop body don't leak across
                // iterations (mirrors how other block bodies push/pop).
                // `loop do |i|` binds a 0-based iteration counter, fresh in each
                // iteration's scope (so the body can't leak a mutation into the
                // next round).
                long long iter = 0;
                while (true) {
                    pushEnv();
                    if (node.counter && *node.counter != "_") {
                        m_env->define(*node.counter, Value::integer(iter));
                    }
                    iter++;
                    try {
                        evalBody(node.body);
                    } catch (const BreakException&) {
                        popEnv();
                        break;
                    } catch (const NextException&) {
                        popEnv();
                        continue;
                    } catch (...) {
                        popEnv();
                        throw;
                    }
                    popEnv();
                }
                return Value::unit();
            } else if constexpr (std::is_same_v<T, ast::WhileExpr>) {
                while (true) {
                    auto cond = node.condition ? eval(*node.condition) : Value::boolean(false);
                    if (!cond->isTrue()) {
                        break;
                    }
                    pushEnv();
                    try {
                        evalBody(node.body);
                    } catch (const BreakException&) {
                        popEnv();
                        break;
                    } catch (const NextException&) {
                        popEnv();
                        continue;
                    } catch (...) {
                        popEnv();
                        throw;
                    }
                    popEnv();
                }
                return Value::unit();
            } else if constexpr (std::is_same_v<T, ast::BreakExpr>) {
                throw BreakException{};
            } else if constexpr (std::is_same_v<T, ast::NextExpr>) {
                throw NextException{};
            } else if constexpr (std::is_same_v<T, ast::UpperIdentifier>) {
                // A single capital is a type variable: the type its call passed
                // (`A` in `A.identity`, §12 step 7).
                if (node.name.size() == 1) {
                    if (auto passed = passedType(node.name)) {
                        return passed;
                    }
                }
                // A type named as a value is its `Type` record, as the checker typed
                // it (`Type<String>`).
                if (auto value = m_programs.typeValueOf(expr)) {
                    if (auto constructor = importedConstructor(expr, node.name)) {
                        return constructor;
                    }
                    return structuredTypeValue(*value);
                }
                // Look up in environment first (variants, modules, record namespaces,
                // ALL_CAPS constants like `let MAX_RETRIES = 3`).
                // All valid capitalized names (declared variants, stdlib modules,
                // user record types) are registered in the environment at
                // declaration time. An unknown name here is a real error.
                // The enclosing modules' own declarations come first: a private
                // `record Session` in DB.Sessions is what a bare `Session` there
                // names, even when the program imported Net.HTTP.WebSocket's
                // `Session` into the global scope (kexhq/kex#539).
                ValuePtr val;
                // A module's constructor the checker resolved (brought in by a
                // `using` of its type, say): bound under that module.
                if (const auto& target = m_programs.targetOf(expr);
                    target.kind == hir::TargetKind::Constructor) {
                    val = m_env->get(
                        kex::mangle::qualify(kex::mangle::scopeOf(target.owner), node.name));
                }
                for (auto scope = m_currentModule; !val && !scope.empty();) {
                    val = m_env->get(kex::mangle::qualify(scope, node.name));
                    const auto dot = scope.rfind('.');
                    if (dot == std::string::npos) {
                        break;
                    }
                    scope.resize(dot);
                }
                if (!val) {
                    // A variant inlined from a compiled constant is never the
                    // placeholder of a source name spelled the same.
                    val = (node.reifiedConstructor ? m_globalEnv : m_env)->get(node.name);
                }
                if (val) {
                    return autoCallZeroArgConstant(node.name, val, &expr);
                }
                throw RuntimeError("undefined identifier: " + node.name, expr.location);
            } else if constexpr (std::is_same_v<T, ast::TryExpr>) {
                auto value = eval(*node.operand);
                if (auto* var = std::get_if<VariantValue>(&value->data)) {
                    if (var->tag == "Ok" && !var->args.empty()) {
                        return var->args[0];
                    }
                    if (var->tag == "Error" && !var->args.empty()) {
                        throw TryException(var->args[0]);
                    }
                    if (var->tag == "Just" && !var->args.empty()) {
                        return var->args[0];
                    }
                    if (var->tag == "None" || (var->tag == "Error" && var->args.empty())) {
                        throw TryException(Value::none());
                    }
                }
                // Some native Optional-returning APIs erase Just on success and
                // return the payload directly, while retaining None on failure.
                // X                // type; this identity fallback preserves that native ABI.
                return value;
            } else if constexpr (std::is_same_v<T, ast::TryingExpr>) {
                const auto scope = faultScope();
                try {
                    return evalScopedBody(node.body);
                } catch (const ProgramError& fault) {
                    if (!rescuableFault(fault)) {
                        throw;
                    }
                    return evalRescue(node.rescue, rescuedFault(fault, scope), expr.location);
                } catch (TryException& e) {
                    return evalRescue(node.rescue, e.error(), expr.location);
                }
            } else if constexpr (std::is_same_v<T, ast::ErrorNode>) {
                throw RuntimeError(
                    "Attempted to evaluate a parse error node: " + node.message, expr.location);
            } else if constexpr (std::is_same_v<T, ast::SpawnExpr>) {
                auto pid = m_scheduler->spawn(node.body, m_env);
                return Value::process(pid, m_scheduler.get());
            } else if constexpr (std::is_same_v<T, ast::ReceiveExpr>) {
                return m_scheduler->blockingReceive(node);
            } else if constexpr (std::is_same_v<T, ast::WithExpr>) {
                std::string capabilityName = node.capability.dotted();
                auto replacement = node.value ? eval(*node.value) : Value::none();
                m_capabilityBindings.emplace_back(canonicalCapability(capabilityName), replacement);
                // Pop on the way out however the body leaves — a `return`, a
                // `break`, or a raised error must not leak the substitution into
                // the code that follows.
                struct Pop {
                    std::vector<std::pair<std::string, ValuePtr>>& stack;
                    ~Pop() {
                        stack.pop_back();
                    }
                } pop{m_capabilityBindings};
                auto result = Value::none();
                for (const auto& item : node.body) {
                    if (item) {
                        result = eval(*item);
                    }
                }
                return result;
            } else if constexpr (std::is_same_v<T, ast::UsingExpr>) {
                std::string moduleName = node.module.dotted();
                auto it = m_moduleRegistry.find(moduleName);
                if (it == m_moduleRegistry.end()) {
                    moduleName = ensureModuleLoaded(moduleName, expr.location);
                    it = m_moduleRegistry.find(moduleName);
                    if (it == m_moduleRegistry.end()) {
                        throw RuntimeError("unknown module: " + moduleName, expr.location);
                    }
                }
                const bool scoped = !node.body.empty();
                // A block's value is its last expression's.
                auto result = Value::unit();
                if (scoped) {
                    pushEnv();
                }
                try {
                    for (const auto& [name, value] : it->second.exports) {
                        if (node.alias && node.onlyNames.empty()) {
                            break;
                        }
                        if (!node.onlyNames.empty() &&
                            std::find(node.onlyNames.begin(), node.onlyNames.end(), name) ==
                                node.onlyNames.end()) {
                            continue;
                        }
                        if (std::find(node.exceptNames.begin(), node.exceptNames.end(), name) !=
                            node.exceptNames.end()) {
                            continue;
                        }
                        defineImported(
                            name, name, moduleName, !node.onlyNames.empty(), "", value,
                            expr.location);
                    }
                    if (m_usingModules.empty()) {
                        m_usingModules.emplace_back();
                    }
                    m_usingModules.back().insert(moduleName);
                    if (node.alias) {
                        m_env->define(*node.alias, Value::module(moduleName));
                    }
                    for (const auto& e : node.body) {
                        if (e) {
                            result = eval(*e);
                        }
                    }
                } catch (...) {
                    if (scoped) {
                        popEnv();
                    }
                    throw;
                }
                if (scoped) {
                    popEnv();
                }
                return result;
            } else {
                return Value::none();
            }
        },
        expr.kind);
}

auto Evaluator::evalBinaryOp(
    TokenType op, const ValuePtr& left, const ValuePtr& right, SourceLocation loc) -> ValuePtr {
    // A placeholder can be carried through a typed operator that constructs
    // data (for example TextColumn == userId constructs EqCond). It cannot be
    // used by primitive operators, which need the value now. A placeholder
    // receiver has no type for function dispatch, so only the RHS can pass.
    const auto* leftPlaceholder = std::get_if<PlaceholderValue>(&left->data);
    const auto* rightPlaceholder = std::get_if<PlaceholderValue>(&right->data);
    if (leftPlaceholder) {
        throw PlaceholderMisuse(leftPlaceholder->name, "this operator");
    }

    // Operator overloading: `make Type do let +(other) -> Type ... end`
    // registers "Type.+", dispatched here through the same receiver-type
    // resolution as dot calls (including ADT variants), before built-ins.
    std::string opSymbol;
    switch (op) {
        case TokenType::Plus: opSymbol = "+"; break;
        case TokenType::Minus: opSymbol = "-"; break;
        case TokenType::Star: opSymbol = "*"; break;
        case TokenType::Slash: opSymbol = "/"; break;
        case TokenType::Percent: opSymbol = "%"; break;
        case TokenType::Caret: opSymbol = "^"; break;
        case TokenType::EqEq: opSymbol = "=="; break;
        case TokenType::NotEq: opSymbol = "!="; break;
        case TokenType::LessThan: opSymbol = "<"; break;
        case TokenType::GreaterThan: opSymbol = ">"; break;
        case TokenType::LessEq: opSymbol = "<="; break;
        case TokenType::GreaterEq: opSymbol = ">="; break;
        case TokenType::AmpAmp: opSymbol = "&&"; break;
        case TokenType::PipePipe: opSymbol = "||"; break;
        default: break;
    }
    // Numeric pairs use primitive arithmetic and ordering, matching the
    // type checker. A numeric receiver can still overload an operator for
    // a nonnumeric RHS, such as an integer byte count and a Measure.
    auto numeric = [](const ValuePtr& value) {
        return std::holds_alternative<IntValue>(value->data) ||
               std::holds_alternative<BigIntValue>(value->data) ||
               std::holds_alternative<FloatValue>(value->data);
    };
    // Whether the overload `name` resolved to declares a parameter `right`
    // can be passed as. A native operator, or a clause with nothing written
    // on its parameter, takes anything.
    auto overloadAccepts = [&](const std::string& name) {
        const auto defs = m_functionDefs.find(name);
        if (defs == m_functionDefs.end()) {
            return true;
        }
        for (const auto* def : defs->second) {
            if (!def) {
                continue;
            }
            for (const auto& clause : def->clauses) {
                if (clause.params.empty()) {
                    return true;
                }
                const auto* declared = dispatchParamType(clause.params.back());
                if (!declared || runtimeTypeMatches(right, *declared)) {
                    return true;
                }
            }
        }
        return false;
    };
    // Two strings, or two chars, are primitives the same way: they order and
    // join natively. Dispatched like a record, `"pear" > "apple"` found
    // Comparable's `>`, built on `compare`, which String's own `compare`
    // answers with `<`, and the walker recursed until the stack ran out.
    auto sameTextual = [](const ValuePtr& a, const ValuePtr& b) {
        return (std::holds_alternative<StringValue>(a->data) &&
                std::holds_alternative<StringValue>(b->data)) ||
               (std::holds_alternative<CharValue>(a->data) &&
                std::holds_alternative<CharValue>(b->data));
    };
    // A primitive receiver takes only an overload that names what it accepts,
    // such as `make Integer do let *(m: Measure)`. Comparable's unannotated
    // `<` would otherwise take `"x" < 1`, ask String's `compare`, which
    // answers with `<` again, and the walker recursed until the stack ran
    // out instead of raising "Cannot compare String and Integer".
    auto primitive = [&](const ValuePtr& value) {
        return numeric(value) || std::holds_alternative<StringValue>(value->data) ||
               std::holds_alternative<CharValue>(value->data);
    };
    auto overloadDeclares = [&](const std::string& name) {
        const auto defs = m_functionDefs.find(name);
        if (defs == m_functionDefs.end()) {
            return false;
        }
        for (const auto* def : defs->second) {
            if (!def) {
                continue;
            }
            for (const auto& clause : def->clauses) {
                if (clause.params.empty()) {
                    continue;
                }
                const auto* declared = dispatchParamType(clause.params.back());
                if (declared && runtimeTypeMatches(right, *declared)) {
                    return true;
                }
            }
        }
        return false;
    };
    if (!opSymbol.empty() && !(numeric(left) && numeric(right)) && !sameTextual(left, right)) {
        // A parameter declared `This` is the left operand's type, as it is a
        // receiver's in a call: `let ==(o: This)` took no record, and `==`
        // compared the fields instead (kexhq/kex#1375). Not for a record
        // named like a built-in type: `Number`'s operators are the built-in
        // Number's, as declaredCompare says.
        const auto leftType = dispatchTypeName(left);
        const ThisTypeScope thisTypeScope{
            m_dispatchThisType,
            std::exchange(
                m_dispatchThisType,
                semantic::isPrimitiveTypeName(declaredTypeName(left)) ? std::string{} : leftType)};
        std::vector<ValuePtr> operatorArgs{left, right};
        auto resolvedName = resolveFunctionName(left, opSymbol, &operatorArgs);
        const bool equality = opSymbol == "==" || opSymbol == "!=";
        // `==` and `!=` keep structural equality for whatever an overload
        // does not take: `let ==(value: String) -> Cond` is what `col ==
        // "x"` means, and comparing two Cols still compares them
        // (kexhq/kex#486).
        if (resolvedName != opSymbol && (!equality || overloadAccepts(resolvedName)) &&
            (!primitive(left) || overloadDeclares(resolvedName))) {
            return callFunction(resolvedName, {left, right}, {}, loc);
        }
        if (rightPlaceholder) {
            throw PlaceholderMisuse(rightPlaceholder->name, "this operator");
        }
        // `!=` where no `!=` overload applies is the negation of an
        // overloaded `==`, so `a != b` and `!(a == b)` always agree. The
        // checker allows it only where that `==` answers a Bool.
        if (opSymbol == "!=") {
            std::vector<ValuePtr> equalityArgs{left, right};
            const auto equalName = resolveFunctionName(left, "==", &equalityArgs);
            if (equalName != "==" && overloadAccepts(equalName)) {
                return Value::boolean(!callFunction(equalName, {left, right}, {}, loc)->isTrue());
            }
        }
    }

    if (rightPlaceholder) {
        throw PlaceholderMisuse(rightPlaceholder->name, "this operator");
    }

    // li/ri stay the int64_t fast path for the overwhelmingly common case;
    // leftInt/rightInt (set for either IntValue or BigIntValue) are the
    // arbitrary-precision fallback — overflow promotes into it, and once
    // a value is already a BigIntValue every further op goes through it.
    auto* li = std::get_if<IntValue>(&left->data);
    auto* ri = std::get_if<IntValue>(&right->data);
    auto leftInt = asInteger(left);
    auto rightInt = asInteger(right);
    auto* lf = std::get_if<FloatValue>(&left->data);
    auto* rf = std::get_if<FloatValue>(&right->data);
    auto* ls = std::get_if<StringValue>(&left->data);
    auto* rs = std::get_if<StringValue>(&right->data);
    auto* lc = std::get_if<CharValue>(&left->data);
    auto* rc = std::get_if<CharValue>(&right->data);

    // Lossy (outside double's 53-bit exact-integer range) conversion of an
    // Integer-like value for mixed Integer/Float arithmetic — same
    // tradeoff every other Int->Float promotion here already accepts.
    auto intToDouble = [](IntValue* iv, const mpz_class& asMpz) -> double {
        return iv ? static_cast<double>(iv->value) : nearestDouble(asMpz);
    };

    // Float arithmetic that would produce NaN or Infinity raises instead —
    // including overflow like `1.0e308 * 10.0`, which BEAM also rejects. See
    // nonFiniteFloatError.
    auto floatOp = [&loc](double v, const char* what) -> ValuePtr {
        if (auto error = nonFiniteFloatError(v, what)) {
            throw RuntimeError(*error, loc);
        }
        return Value::floating(v);
    };

    switch (op) {
        case TokenType::Plus:
            if (li && ri) {
                int64_t result;
                if (!__builtin_add_overflow(li->value, ri->value, &result)) {
                    return Value::integer(result);
                }
            }
            if (leftInt && rightInt) {
                return integerResult(*leftInt + *rightInt);
            }
            if (lf && rf) {
                return floatOp(lf->value + rf->value, "Float addition");
            }
            if (leftInt && rf) {
                return floatOp(intToDouble(li, *leftInt) + rf->value, "Float addition");
            }
            if (lf && rightInt) {
                return floatOp(lf->value + intToDouble(ri, *rightInt), "Float addition");
            }
            // String and Char concatenate as text — e.g. 'a' + 'b' == "ab",
            // "ab" + 'c' == "abc". This is broader than the Char/String
            // *equality* rule (Char isn't a String for ==) — here we just
            // want "what text does this contribute", which a bare Char
            // answers fine; see textContent vs. stringText in value.cxx.
            // A [Char] is a list and concatenates as one, just above.
            {
                auto* ll = std::get_if<ListValue>(&left->data);
                auto* rl = std::get_if<ListValue>(&right->data);
                if (ll && rl) {
                    chargeCompileTime(
                        (ll->elements.size() + rl->elements.size()) * sizeof(ValuePtr));
                    return Value::sharedList(ListElements::concat(ll->elements, rl->elements));
                }
            }
            if (auto lt = textContent(left)) {
                if (auto rt = textContent(right)) {
                    refuseOversizedAtCompileTime(lt->size() + rt->size());
                    return Value::string(*lt + *rt);
                }
            }
            throw RuntimeError("cannot add " + left->typeName() + " and " + right->typeName(), loc);

        case TokenType::Minus:
            if (li && ri) {
                int64_t result;
                if (!__builtin_sub_overflow(li->value, ri->value, &result)) {
                    return Value::integer(result);
                }
            }
            if (leftInt && rightInt) {
                return integerResult(*leftInt - *rightInt);
            }
            if (lf && rf) {
                return floatOp(lf->value - rf->value, "Float subtraction");
            }
            if (leftInt && rf) {
                return floatOp(intToDouble(li, *leftInt) - rf->value, "Float subtraction");
            }
            if (lf && rightInt) {
                return floatOp(lf->value - intToDouble(ri, *rightInt), "Float subtraction");
            }
            throw RuntimeError(
                "cannot subtract " + left->typeName() + " and " + right->typeName(), loc);

        case TokenType::Star:
            if (li && ri) {
                int64_t result;
                if (!__builtin_mul_overflow(li->value, ri->value, &result)) {
                    return Value::integer(result);
                }
            }
            if (leftInt && rightInt) {
                return integerResult(*leftInt * *rightInt);
            }
            if (lf && rf) {
                return floatOp(lf->value * rf->value, "Float multiplication");
            }
            if (leftInt && rf) {
                return floatOp(intToDouble(li, *leftInt) * rf->value, "Float multiplication");
            }
            if (lf && rightInt) {
                return floatOp(lf->value * intToDouble(ri, *rightInt), "Float multiplication");
            }
            throw RuntimeError(
                "cannot multiply " + left->typeName() + " and " + right->typeName(), loc);

        case TokenType::Slash:
            if (rightInt && *rightInt == 0) {
                throw RuntimeError("division by zero", loc);
            }
            if (rf && rf->value == 0.0) {
                throw RuntimeError("division by zero", loc);
            }
            // The smallest 64-bit number by -1 does not fit, and the processor traps.
            if (li && ri && ri->value != -1) {
                return Value::integer(li->value / ri->value);
            }
            if (leftInt && rightInt) {
                return integerResult(*leftInt / *rightInt);
            }
            if (lf && rf) {
                return floatOp(lf->value / rf->value, "Float division");
            }
            if (leftInt && rf) {
                return floatOp(intToDouble(li, *leftInt) / rf->value, "Float division");
            }
            if (lf && rightInt) {
                return floatOp(lf->value / intToDouble(ri, *rightInt), "Float division");
            }
            throw RuntimeError(
                "cannot divide " + left->typeName() + " and " + right->typeName(), loc);

        case TokenType::Percent:
            if (li && ri) {
                if (ri->value == 0) {
                    throw RuntimeError("modulo by zero", loc);
                }
                // As for `/`: the processor traps on the smallest 64-bit number.
                return Value::integer(ri->value == -1 ? 0 : li->value % ri->value);
            }
            if (leftInt && rightInt) {
                if (*rightInt == 0) {
                    throw RuntimeError("modulo by zero", loc);
                }
                return integerResult(*leftInt % *rightInt);
            }
            throw RuntimeError("modulo requires integers", loc);

        case TokenType::Caret:
            // Preserve integer arithmetic (including arbitrary-precision
            // results) for non-negative integer exponents; fractional and
            // negative powers follow the floating-point Math.pow behavior.
            if (leftInt && rightInt && *rightInt >= 0 && rightInt->fits_ulong_p()) {
                mpz_class result;
                mpz_pow_ui(result.get_mpz_t(), leftInt->get_mpz_t(), rightInt->get_ui());
                return integerResult(std::move(result));
            }
            if (leftInt && rightInt) {
                return floatOp(
                    std::pow(intToDouble(li, *leftInt), intToDouble(ri, *rightInt)),
                    "exponentiation");
            }
            if (lf && rf) {
                return floatOp(std::pow(lf->value, rf->value), "exponentiation");
            }
            if (leftInt && rf) {
                return floatOp(std::pow(intToDouble(li, *leftInt), rf->value), "exponentiation");
            }
            if (lf && rightInt) {
                return floatOp(std::pow(lf->value, intToDouble(ri, *rightInt)), "exponentiation");
            }
            throw RuntimeError("exponentiation requires numbers", loc);

        case TokenType::EqEq: return Value::boolean(valuesEqual(left, right));
        case TokenType::NotEq: return Value::boolean(!valuesEqual(left, right));

        case TokenType::LessThan:
            if (li && ri) {
                return Value::boolean(li->value < ri->value);
            }
            if (leftInt && rightInt) {
                return Value::boolean(*leftInt < *rightInt);
            }
            if (lf && rf) {
                return Value::boolean(lf->value < rf->value);
            }
            // Mixed Integer/Float promotes, exactly as the arithmetic
            // operators above do — ordering must not be the one place where
            // `1 < 1.5` is an error.
            if (leftInt && rf) {
                return Value::boolean(compareIntegerFloat(*leftInt, rf->value) < 0);
            }
            if (lf && rightInt) {
                return Value::boolean(0 < compareIntegerFloat(*rightInt, lf->value));
            }
            if (ls && rs) {
                return Value::boolean(ls->value < rs->value);
            }
            if (lc && rc) {
                return Value::boolean(lc->value < rc->value);
            }
            throw RuntimeError(
                "cannot compare " + left->typeName() + " and " + right->typeName(), loc);

        case TokenType::GreaterThan:
            if (li && ri) {
                return Value::boolean(li->value > ri->value);
            }
            if (leftInt && rightInt) {
                return Value::boolean(*leftInt > *rightInt);
            }
            if (lf && rf) {
                return Value::boolean(lf->value > rf->value);
            }
            if (leftInt && rf) {
                return Value::boolean(compareIntegerFloat(*leftInt, rf->value) > 0);
            }
            if (lf && rightInt) {
                return Value::boolean(0 > compareIntegerFloat(*rightInt, lf->value));
            }
            if (ls && rs) {
                return Value::boolean(ls->value > rs->value);
            }
            if (lc && rc) {
                return Value::boolean(lc->value > rc->value);
            }
            throw RuntimeError(
                "cannot compare " + left->typeName() + " and " + right->typeName(), loc);

        case TokenType::LessEq:
            if (li && ri) {
                return Value::boolean(li->value <= ri->value);
            }
            if (leftInt && rightInt) {
                return Value::boolean(*leftInt <= *rightInt);
            }
            if (lf && rf) {
                return Value::boolean(lf->value <= rf->value);
            }
            if (leftInt && rf) {
                return Value::boolean(compareIntegerFloat(*leftInt, rf->value) <= 0);
            }
            if (lf && rightInt) {
                return Value::boolean(0 <= compareIntegerFloat(*rightInt, lf->value));
            }
            if (ls && rs) {
                return Value::boolean(ls->value <= rs->value);
            }
            if (lc && rc) {
                return Value::boolean(lc->value <= rc->value);
            }
            throw RuntimeError(
                "cannot compare " + left->typeName() + " and " + right->typeName(), loc);

        case TokenType::GreaterEq:
            if (li && ri) {
                return Value::boolean(li->value >= ri->value);
            }
            if (leftInt && rightInt) {
                return Value::boolean(*leftInt >= *rightInt);
            }
            if (lf && rf) {
                return Value::boolean(lf->value >= rf->value);
            }
            if (leftInt && rf) {
                return Value::boolean(compareIntegerFloat(*leftInt, rf->value) >= 0);
            }
            if (lf && rightInt) {
                return Value::boolean(0 >= compareIntegerFloat(*rightInt, lf->value));
            }
            if (ls && rs) {
                return Value::boolean(ls->value >= rs->value);
            }
            if (lc && rc) {
                return Value::boolean(lc->value >= rc->value);
            }
            throw RuntimeError(
                "cannot compare " + left->typeName() + " and " + right->typeName(), loc);

        case TokenType::AmpAmp: return Value::boolean(left->isTrue() && right->isTrue());

        case TokenType::PipePipe: return Value::boolean(left->isTrue() || right->isTrue());

        default: throw RuntimeError("unknown operator", loc);
    }
}

auto Evaluator::showErasedArgument(
    const ast::Expr& call, size_t index, const ast::Expr* argument, ValuePtr value) -> ValuePtr {
    if (!argument) {
        return value;
    }
    // The checker's answer: a distinct type's value given for a `Showable`
    // parameter, which only that type's own `showValue` shows right.
    const auto* type = m_programs.shownThroughOf(call, index);
    if (!type) {
        return value;
    }
    const auto function = *type + ".showValue";
    if (!m_functionValues.count(function) && !m_env->get(function)) {
        return value;
    }
    return callFunction(function, {std::move(value)}, {}, argument->location);
}

auto Evaluator::evalUnaryOp(TokenType op, const ValuePtr& operand, SourceLocation loc) -> ValuePtr {
    if (const auto* ph = std::get_if<PlaceholderValue>(&operand->data)) {
        throw PlaceholderMisuse(ph->name, "this operator");
    }
    switch (op) {
        case TokenType::Minus:
            if (auto* i = std::get_if<IntValue>(&operand->data)) {
                // -INT64_MIN doesn't fit in int64_t — promote rather than
                // silently wrap/UB, same as the overflow-checked binary ops.
                // mpz_class built via decimal string, not
                // static_cast<long>: `long` is 32-bit on wasm32, unlike
                // every native (LP64) target this project has built on
                // before — see value.cxx's asInteger/integerResult.
                if (i->value == INT64_MIN) {
                    return Value::bigInteger(-mpz_class(std::to_string(i->value)));
                }
                return Value::integer(-i->value);
            }
            if (auto* bi = std::get_if<BigIntValue>(&operand->data)) {
                return Value::bigInteger(-bi->value);
            }
            if (auto* f = std::get_if<FloatValue>(&operand->data)) {
                return Value::floating(-f->value);
            }
            throw RuntimeError("cannot negate " + operand->typeName(), loc);

        case TokenType::Bang: return Value::boolean(!operand->isTrue());

        default: throw RuntimeError("unknown unary operator", loc);
    }
}

// A semantic::StructuredType as the Kex `Type` record it stands for.
// Is this name bound to a module value (directly, or inside the module being
// evaluated)? Modules registered without a mangled prefix live here.
auto Evaluator::knownModuleValue(const std::string& name) const -> bool {
    auto binding = m_env->get(name);
    if (binding && std::holds_alternative<ModuleValue>(binding->data)) {
        return true;
    }
    if (m_currentModule.empty()) {
        return false;
    }
    auto scoped = m_env->get(kex::mangle::qualify(m_currentModule, name));
    return scoped && std::holds_alternative<ModuleValue>(scoped->data);
}

auto Evaluator::structuredTypeValue(const semantic::StructuredType& type) -> ValuePtr {
    std::vector<ValuePtr> args;
    for (const auto& arg : type.args) {
        args.push_back(structuredTypeValue(arg));
    }
    return Value::record(
        "Type", {
                    {"name", Value::string(type.name)},
                    {"args", Value::list(std::move(args))},
                    {"pure?", Value::boolean(type.pure)},
                });
}

auto Evaluator::makeCurriedCall(
    std::string fnName,
    int arity,
    bool isOp,
    bool isUnaryOp,
    TokenType opToken,
    std::vector<ValuePtr> boundArgs) -> ValuePtr {
    if (arity < 0 || static_cast<int>(boundArgs.size()) >= arity) {
        if (isUnaryOp && !boundArgs.empty()) {
            return evalUnaryOp(TokenType::Bang, boundArgs[0], {});
        }
        if (isOp && boundArgs.size() >= 2) {
            return evalBinaryOp(opToken, boundArgs[0], boundArgs[1], {});
        }
        // `~done` on a record with a `done` field reads the field, as BEAM
        // does and the checker types it: no function named `done` exists, so
        // the call below failed with "Undefined function: done" (kexhq/kex#775).
        if (boundArgs.size() == 1 && boundArgs[0] && !m_functionDefs.contains(fnName) &&
            !m_env->get(fnName)) {
            if (const auto* record = std::get_if<RecordValue>(&boundArgs[0]->data)) {
                if (const auto field = record->fields.find(fnName); field != record->fields.end()) {
                    return field->second;
                }
            }
        }
        return callFunction(fnName, std::move(boundArgs), {}, {});
    }
    auto lambda = std::make_shared<Value>();
    lambda->data = FunctionValue{
        "~" + fnName,
        [this, fnName, arity, isOp, isUnaryOp, opToken,
         written = LexicalScope{m_env, m_currentModule},
         boundArgs = std::move(boundArgs)](std::vector<ValuePtr> more) mutable -> ValuePtr {
            WithinScope within{*this, written};
            auto next = boundArgs;
            for (auto& v : more) {
                next.push_back(std::move(v));
            }
            return makeCurriedCall(fnName, arity, isOp, isUnaryOp, opToken, std::move(next));
        }};
    return lambda;
}

auto Evaluator::callFunction(
    const std::string& name, std::vector<ValuePtr> args, NamedArgs namedArgs, SourceLocation loc)
    -> ValuePtr {
    checkDeadline();
    // Each Kex call is many C++ frames here: recursion deep enough to reach
    // the end of the process's stack is an error, not a crash.
    if (Fiber::stackExhausted()) [[unlikely]] {
        throw RuntimeError("stack overflow: recursion too deep in '" + name + "'", loc);
    }
    // Every call is one level deeper until it returns or throws.
    struct DepthGuard {
        int64_t* depth;
        ~DepthGuard() {
            if (depth) {
                --*depth;
            }
        }
    } depthGuard{m_sandbox ? &m_sandboxDepth : nullptr};
    if (m_sandbox && ++m_sandboxDepth > m_sandbox->maxDepth) [[unlikely]] {
        throw SandboxViolation(
            SandboxViolation::Kind::DepthLimit,
            "Evaluator sandbox: call depth limit reached (maxDepth: " +
                std::to_string(m_sandbox->maxDepth) + ")",
            m_sandbox->maxDepth);
    }
    // BEAM-style reduction-counted auto-yield: placed at function-call
    // boundaries, the same kind of safe point BEAM itself uses, so a compute-bound process that never calls
    // `receive` still gives other processes a turn periodically.
    m_scheduler->tickReduction();
    // The testing DSL's natives are handed only their arguments; `it` needs the
    // call site to tell an editor where the case is (kexhq/kex#199).
    if (loc.line > 0) {
        m_lastCallLocation = loc;
    }

    std::string lookupName = name;
    if (!m_currentModule.empty() && !kex::mangle::hasScope(name)) {
        // Innermost module first, then each enclosing one — the same lexical
        // rule the resolver applies, so `Outer.Inner` sees `Outer`'s names
        // and every module body sees the file's. A type's own function is not
        // one of a module's names, even of the module named like the type:
        // in `module Rational`, `text.to(Integer)` is not `make Rational`'s
        // `to(Integer)`.
        for (auto scope = m_currentModule; !scope.empty();) {
            const auto scopedName = kex::mangle::qualify(scope, name);
            if (m_env->get(scopedName) && !m_makeOnlyFunctions.contains(scopedName)) {
                lookupName = scopedName;
                break;
            }
            const auto dot = scope.rfind('.');
            if (dot == std::string::npos) {
                break;
            }
            scope.resize(dot);
        }
    }
    auto val = m_env->get(lookupName);
    if (!val && !name.empty() && kex::startsUppercase(name)) {
        for (const auto& [modName, entry] : m_moduleRegistry) {
            auto eit = entry.exports.find(name);
            if (eit != entry.exports.end()) {
                lookupName = kex::mangle::qualify(modName, name);
                val = eit->second;
                break;
            }
        }
    }
    // A bare function that cannot take this many arguments does not claim
    // the call, as in the checker: under `using Regex` and `using Template`,
    // `scan(text, re)` is String's `scan` called bare, not `Template.scan`,
    // which takes one.
    if (val && !args.empty() && namedArgs.empty() && !kex::mangle::hasScope(name) &&
        rejectsArity(lookupName, val, args.size())) {
        if (auto resolvedName = resolveFunctionName(args[0], name, &args); resolvedName != name) {
            if (auto function = m_env->get(resolvedName)) {
                lookupName = std::move(resolvedName);
                val = function;
            }
        }
    }
    // Bare UFCS (`map(xs, f)`) is equivalent to receiver syntax
    // (`xs.map(f)`). Once a public native alias is removed, route the call to
    // the source-owned receiver function selected from argument zero.
    if (!val && !args.empty() && !kex::mangle::hasScope(name)) {
        auto resolvedName = resolveFunctionName(args[0], name, &args);
        if (resolvedName != name) {
            lookupName = std::move(resolvedName);
            val = m_env->get(lookupName);
        }
    }
    // A bare call inside a `make` block naming one of its own functions: the
    // receiver is implicit at the call site exactly as it is in the
    // definition, so `decorate(@name)` means `this.decorate(@name)`. Without
    // it a function could not call a sibling — or itself recursively — without
    // spelling `this.`, and the attempt died here as "Undefined function"
    // (rodolfo docs/kex-issues.md #13, kexhq/kex#281).
    if (!val && !kex::mangle::hasScope(name)) {
        if (auto receiver = m_env->get("this")) {
            std::vector<ValuePtr> withReceiver{receiver};
            withReceiver.insert(withReceiver.end(), args.begin(), args.end());
            auto resolvedName = resolveFunctionName(receiver, name, &withReceiver);
            if (resolvedName != name) {
                if (auto function = m_env->get(resolvedName)) {
                    lookupName = std::move(resolvedName);
                    val = function;
                    args = std::move(withReceiver);
                }
            }
        }
    }
    if (!val) {
        throw RuntimeError("undefined function: " + sourceName(name), loc);
    }

    if (auto* func = std::get_if<FunctionValue>(&val->data)) {
        if (func->native) {
            // Reorder: place named args into correct positions based on param names
            if (!namedArgs.empty()) {
                // `lookupName` is the call-site spelling — for a call through
                // a local bound by `~name` (e.g. `let f = ~greet; f(x: ...)`)
                // that's the LOCAL's name ("f"), which was never declared as
                // a function and has no entry in `m_functionDefs`. The
                // FunctionValue itself still remembers what it was captured
                // from (`func->name`, "greet" or "~greet" for a partial
                // capture) — fall back to that so named-arg matching resolves
                // by the CAPTURED function's real parameter names instead of
                // silently matching by the call site's written order
                // (kexhq/kex#309).
                std::string defLookupKey = lookupName;
                if (!m_functionDefs.count(defLookupKey)) {
                    auto captured = func->name;
                    if (!captured.empty() && captured.front() == '~') {
                        captured.erase(0, 1);
                    }
                    if (m_functionDefs.count(captured)) {
                        defLookupKey = std::move(captured);
                    }
                }
                // A bare name a `using` imported: the definition is filed
                // under its module (`Supervisor::supervisor`), so find the
                // qualified entry bound to this very function. Without it the
                // named argument was appended after the positional ones —
                // `supervisor(restart: :all, [...])` passed the list as
                // `restart`.
                if (!m_functionDefs.count(defLookupKey) && !kex::mangle::hasScope(defLookupKey)) {
                    const auto suffix = std::string(kex::mangle::kSeparator) + defLookupKey;
                    for (const auto& [key, _] : m_functionDefs) {
                        if (key.size() > suffix.size() &&
                            key.compare(key.size() - suffix.size(), suffix.size(), suffix) == 0 &&
                            m_env->get(key) == val) {
                            defLookupKey = key;
                            break;
                        }
                    }
                }
                auto it = m_functionDefs.find(defLookupKey);
                if (it != m_functionDefs.end() && !it->second.empty()) {
                    const auto offset = receiverArgumentOffset(defLookupKey, args);
                    const auto* selected =
                        findNamedClause(defLookupKey, namedArgs, args.size() - offset);
                    // No clause declares one of these labels. Falling back to
                    // clause 0 would drop it, turning `m.to(String, in: kWh)`
                    // into a plain `to(String)` whose answer looks fine and
                    // ignores what was asked for. Say so, and point at the
                    // module that does define a matching clause if there is
                    // one — that is nearly always a missing `using`.
                    if (!selected) {
                        if (auto unknown = unknownNamedArgument(defLookupKey, namedArgs)) {
                            auto message = "unknown named argument `" + *unknown + ":` for `" +
                                           sourceName(defLookupKey) + "`";
                            if (auto module = moduleSupplyingNamedClause(defLookupKey, namedArgs)) {
                                message += " — `" + *module + "` defines a matching `" +
                                           kex::mangle::memberOf(defLookupKey) + "`; add `using " +
                                           *module + "`";
                            }
                            throw RuntimeError(message, loc);
                        }
                    }
                    if (!selected) {
                        throw RuntimeError(
                            "no overload of `" + sourceName(defLookupKey) +
                                "` accepts these named arguments and argument count",
                            loc);
                    }
                    const auto& clause = *selected;
                    const auto receiverOffset = receiverArgumentOffset(defLookupKey, args);
                    // Build full arg list: place named args by matching
                    // param names first, then fill whatever slots remain
                    // (in order) from the positional args. Named-first
                    // matters because `args` may include a trailing
                    // do-block appended as an extra positional value (see
                    // "Handle block as last arg" above) — its destination
                    // param is often last, not at the front, so it must
                    // land in whichever slot is actually still open rather
                    // than wherever index 0 happens to be.
                    size_t totalParams = clause.params.size();
                    std::vector<ValuePtr> fullArgs(totalParams + receiverOffset, nullptr);
                    if (receiverOffset) {
                        fullArgs[0] = std::move(args[0]);
                    }

                    for (auto& [argName, argVal] : namedArgs) {
                        for (size_t i = 0; i < clause.params.size(); i++) {
                            if (clause.params[i].name && *clause.params[i].name == argName) {
                                fullArgs[i + receiverOffset] = std::move(argVal);
                                break;
                            }
                        }
                    }

                    size_t nextSlot = receiverOffset;
                    for (size_t argIndex = receiverOffset; argIndex < args.size(); argIndex++) {
                        auto& a = args[argIndex];
                        while (nextSlot < fullArgs.size() && fullArgs[nextSlot]) {
                            nextSlot++;
                        }
                        if (nextSlot == fullArgs.size()) {
                            break;
                        }
                        fullArgs[nextSlot] = std::move(a);
                    }

                    // Preserve omitted defaults separately from an explicitly
                    // supplied None. Defaults are evaluated by the callee,
                    // in declaration order and in its own lexical scope.
                    for (size_t i = 0; i < clause.params.size(); ++i) {
                        auto& value = fullArgs[i + receiverOffset];
                        if (!value) {
                            value = clause.params[i].defaultValue
                                        ? Value::atom("__kex_default_argument__")
                                        : Value::none();
                        }
                    }

                    return func->native(std::move(fullArgs));
                } else {
                    // No def info — just append named args
                    for (auto& [_, v] : namedArgs) {
                        args.push_back(std::move(v));
                    }
                }
            }
            return func->native(std::move(args));
        }
    }

    throw RuntimeError("'" + sourceName(name) + "' is not callable", loc);
}

auto Evaluator::findNamedClause(
    const std::string& functionName,
    const NamedArgs& namedArgs,
    std::optional<std::size_t> positionalCount) const -> const ast::FunctionClause* {
    auto definitions = m_functionDefs.find(functionName);
    if (definitions == m_functionDefs.end()) {
        return nullptr;
    }

    // Labels first, with the values' types as the tie-breaker: the
    // prelude's `to(String, in: TimeUnit)` and Units.SI's `to(String, in:
    // SIPrefix)` both take `in:`, and the value says which one is meant. Not
    // types alone, since a trait-typed parameter does not check here.
    for (const bool checkTypes : {true, false}) {
        for (const auto* definition : definitions->second) {
            for (const auto& clause : definition->clauses) {
                bool acceptsAll = namedArgsTypeFit(clause, namedArgs, checkTypes);
                if (acceptsAll && positionalCount) {
                    std::vector<std::string> labels;
                    for (const auto& [label, _] : namedArgs) {
                        labels.push_back(label);
                    }
                    acceptsAll = namedArgumentsFit(clause, labels, *positionalCount);
                }
                if (acceptsAll) {
                    return &clause;
                }
            }
        }
    }
    return nullptr;
}

auto Evaluator::namedArgsTypeFit(
    const ast::FunctionClause& clause, const NamedArgs& namedArgs, bool checkTypes) const -> bool {
    return std::all_of(namedArgs.begin(), namedArgs.end(), [&](const auto& named) {
        return std::any_of(clause.params.begin(), clause.params.end(), [&](const auto& param) {
            return param.name && *param.name == named.first &&
                   (!checkTypes || !param.type || !*param.type || !named.second ||
                    runtimeTypeMatches(named.second, **param.type));
        });
    });
}

auto Evaluator::unknownNamedArgument(const std::string& functionName, const NamedArgs& namedArgs)
    const -> std::optional<std::string> {
    auto definitions = m_functionDefs.find(functionName);
    if (definitions == m_functionDefs.end()) {
        return std::nullopt;
    }

    for (const auto& [label, _] : namedArgs) {
        bool declared = false;
        for (const auto* definition : definitions->second) {
            for (const auto& clause : definition->clauses) {
                for (const auto& param : clause.params) {
                    if (param.name && *param.name == label) {
                        declared = true;
                    }
                }
            }
        }
        if (!declared) {
            return label;
        }
    }
    return std::nullopt;
}

auto Evaluator::moduleSupplyingNamedClause(
    const std::string& functionName, const NamedArgs& namedArgs) const
    -> std::optional<std::string> {
    const auto shortName = kex::mangle::memberOf(functionName);

    for (const auto& [key, _] : m_functionDefs) {
        if (!kex::mangle::hasScope(key)) {
            continue;
        }
        if (kex::mangle::memberOf(key) != shortName) {
            continue;
        }
        auto scope = kex::mangle::scopeOf(key);
        if (key == functionName || !m_moduleRegistry.contains(scope)) {
            continue;
        }
        if (findNamedClause(key, namedArgs)) {
            return scope;
        }
    }
    return std::nullopt;
}

auto Evaluator::rejectsArity(
    const std::string& lookupName, const ValuePtr& value, size_t count) const -> bool {
    auto found = m_functionDefs.find(lookupName);
    // A bare name a `using` imported is filed under its module: one of the
    // keys ending in the name, bound to this very function. The keys for a
    // name are collected once, so a call does not walk every definition.
    if (found == m_functionDefs.end() && !kex::mangle::hasScope(lookupName)) {
        if (m_importedDefKeysFor != m_functionDefs.size()) {
            m_importedDefKeys.clear();
            for (const auto& [key, _] : m_functionDefs) {
                if (kex::mangle::hasScope(key)) {
                    m_importedDefKeys[kex::mangle::memberOf(key)].push_back(key);
                }
            }
            m_importedDefKeysFor = m_functionDefs.size();
        }
        if (auto keys = m_importedDefKeys.find(lookupName); keys != m_importedDefKeys.end()) {
            for (const auto& key : keys->second) {
                if (m_env->get(key) == value) {
                    found = m_functionDefs.find(key);
                    break;
                }
            }
        }
    }
    if (found == m_functionDefs.end() || found->second.empty()) {
        return false;
    }
    bool anyClause = false;
    for (const auto* def : found->second) {
        for (const auto& clause : def->clauses) {
            anyClause = true;
            const auto required = static_cast<size_t>(std::count_if(
                clause.params.begin(), clause.params.end(),
                [](const ast::Param& param) { return !param.defaultValue; }));
            if (count >= required && count <= clause.params.size()) {
                return false;
            }
        }
    }
    return anyClause;
}

auto Evaluator::receiverArgumentOffset(
    const std::string& functionName, const std::vector<ValuePtr>& args) const -> size_t {
    if (args.empty()) {
        return 0;
    }

    if (!kex::mangle::hasScope(functionName)) {
        return 0;
    }

    auto scope = kex::mangle::scopeOf(functionName);
    auto receiverType = declaredTypeName(args[0]);
    if (receiverType.empty()) {
        receiverType = dispatchTypeName(args[0]);
    }
    if (scope == receiverType) {
        return 1;
    }
    // `Number` is the `Integer | Float` union rather than an ADT, so the
    // variant table below never maps it — yet its functions take a union
    // receiver, and arity matching must count that implicit argument too
    // (the same union `runtimeTypeMatches` already knows).
    if (scope == "Number" && (receiverType == "Integer" || receiverType == "Float")) {
        return 1;
    }
    // Module-owned records retain their qualified runtime identity
    // (`CollisionWeb.Server`), while a make block written as `make Server`
    // registers `Server::function`. Function resolution applies this same
    // last-segment fallback; arity matching must count its implicit receiver
    // too, or the result depends on which same-named import is encountered.
    if (const auto dot = receiverType.rfind('.');
        dot != std::string::npos && scope == receiverType.substr(dot + 1)) {
        return 1;
    }

    return isVariantOf(args[0], scope) ? 1 : 0;
}

auto Evaluator::registerRuntimeSignature(
    const ast::TypeAnnotation& annotation, const std::string& scope, bool implicitReceiver)
    -> void {
    RuntimeSignature signature;
    if (implicitReceiver) {
        signature.receiverType = scope;
    }
    const ast::TypeExpr* current = annotation.type.get();
    while (current) {
        auto* function = std::get_if<ast::FunctionType>(&current->kind);
        if (!function) {
            break;
        }
        if (function->param) {
            signature.params.push_back(function->param.get());
        }
        current = function->result.get();
    }
    auto name = scope.empty() ? annotation.name : kex::mangle::qualify(scope, annotation.name);
    m_runtimeSignatures[name].push_back(std::move(signature));
}

// How many parameters a written function type declares, counted as the
// checker reads the type (TypeChecker::resolveTypeExpr): `Env -> String` is
// one, `A -> B -> C` two, `(A, B) -> C` two (a parameter list, which a lambda
// `{ |a, b| ... }` fills), `() -> C` none, and a parenthesized result
// (`A -> (B -> C)`) is a function returned, not another parameter. Used to
// tell a handler from a parameterless `Block<A>`, which is otherwise the same
// runtime shape, and one overload's function parameter from another's
// (kexhq/kex#1594).
auto declaredFunctionArity(const ast::FunctionType& type) -> int {
    const auto* list = type.param ? std::get_if<ast::TupleType>(&type.param->kind) : nullptr;
    if (list && list->elements.empty()) {
        return 0;
    }
    int arity = 1;
    const ast::TypeExpr* result = type.result ? type.result.get() : nullptr;
    while (result && !result->parenthesized) {
        const auto* next = std::get_if<ast::FunctionType>(&result->kind);
        if (!next) {
            break;
        }
        ++arity;
        result = next->result ? next->result.get() : nullptr;
    }
    // A tuple that is the only parameter is a parameter list, as the checker
    // reads a block against it (TypeChecker::blockParameterTypes).
    if (arity == 1 && list && list->elements.size() > 1) {
        return static_cast<int>(list->elements.size());
    }
    return arity;
}

auto Evaluator::valueWithinBounds(const ValuePtr& value, const ast::RangePattern& range) const
    -> bool {
    // How the value orders against a literal bound, or nothing when the two
    // are not of one kind (a Char against a number).
    const auto order = [&](const ast::Pattern& side) -> std::optional<int> {
        const auto* literal = std::get_if<ast::LiteralPattern>(&side.kind);
        if (!literal) {
            return std::nullopt;
        }
        const auto sign = [](auto difference) { return (difference > 0) - (difference < 0); };
        const auto& token = literal->literal;
        if (token.type == TokenType::Char) {
            const auto* character = std::get_if<CharValue>(&value->data);
            if (!character) {
                return std::nullopt;
            }
            const auto decoded = utf8::decode(token.value);
            const char32_t bound = decoded.empty() ? U'\0' : decoded.front();
            return sign(static_cast<long long>(character->value) - static_cast<long long>(bound));
        }
        if (token.type != TokenType::Integer && token.type != TokenType::Float) {
            return std::nullopt;
        }
        if (token.type == TokenType::Integer) {
            if (const auto integer = asInteger(value)) {
                return sign(cmp(*integer, mpz_class(token.value)));
            }
        }
        // An Integer against a Float compares as `<` does (compareIntegerFloat).
        const auto ordered = [&](std::partial_ordering order) -> std::optional<int> {
            if (order == std::partial_ordering::unordered) {
                return std::nullopt;
            }
            return order < 0 ? -1 : order > 0 ? 1 : 0;
        };
        const auto* number = std::get_if<FloatValue>(&value->data);
        if (token.type == TokenType::Integer) {
            return number
                       ? ordered(0 <=> compareIntegerFloat(mpz_class(token.value), number->value))
                       : std::nullopt;
        }
        const double bound = std::strtod(token.value.c_str(), nullptr);
        if (number) {
            return sign(number->value - bound);
        }
        if (const auto integer = asInteger(value)) {
            return ordered(compareIntegerFloat(*integer, bound));
        }
        return std::nullopt;
    };
    const auto within = [&](const ast::PatternPtr& side, bool lower) {
        if (!side || std::holds_alternative<ast::WildcardPattern>(side->kind)) {
            return true;
        }
        const auto found = order(*side);
        return found && (lower ? *found >= 0 : *found <= 0);
    };
    return within(range.start, true) && within(range.end, false);
}

auto Evaluator::valueTestOf(const ast::TypeExpr& type) const -> semantic::ValueTestPtr {
    if (const auto* name = std::get_if<ast::TypeName>(&type.kind);
        name && name->parts.size() == 1 && name->parts.front() == kex::names::kThisType) {
        return nullptr;
    }
    return m_programs.valueTestOf(type);
}

auto Evaluator::passes(const ValuePtr& value, const semantic::ValueTest& test, bool whole) const
    -> bool {
    std::unordered_map<std::string, const semantic::ValueTest*> around;
    return passes(value, test, whole, around);
}

auto Evaluator::passes(
    const ValuePtr& value,
    const semantic::ValueTest& test,
    bool whole,
    std::unordered_map<std::string, const semantic::ValueTest*>& around) const -> bool {
    using Kind = semantic::ValueTestKind;
    if (!value) {
        return false;
    }
    if (!test.label.empty()) {
        around[test.label] = &test;
    }
    const auto takes = [&](std::size_t member, const ValuePtr& part) {
        return passes(part, *test.members[member], whole, around);
    };
    switch (test.kind) {
        case Kind::Any: return true;
        case Kind::Named: {
            // A value is of the type the name means, not of any whose name
            // ends alike (`Alpha.Conn`, `Beta.Conn`). A name that is only as
            // written, `Conn`, is matched as one below.
            if (const auto declared = declaredTypeName(value); !declared.empty() && test.settled) {
                return declared == test.name;
            }
            ast::TypeName name;
            for (std::size_t from = 0; from <= test.name.size();) {
                const auto dot = std::min(test.name.find('.', from), test.name.size());
                name.parts.push_back(test.name.substr(from, dot - from));
                from = dot + 1;
            }
            ast::TypeExpr written;
            written.kind = std::move(name);
            return matchesWrittenType(value, written);
        }
        case Kind::SizedInteger: {
            const auto integer =
                dispatchTypeName(value) == names::kIntegerType ? asInteger(value) : std::nullopt;
            const auto [least, most] = integerRange(test.bits, test.isSigned);
            return integer && *integer >= least && *integer <= most;
        }
        case Kind::List: {
            if (const auto* list = std::get_if<ListValue>(&value->data)) {
                return !whole || std::ranges::all_of(list->elements, [&](const auto& element) {
                    return takes(0, element);
                });
            }
            return test.members[0]->kind == Kind::Named &&
                   test.members[0]->name == names::kCharType &&
                   std::holds_alternative<StringValue>(value->data);
        }
        case Kind::Map: {
            const auto* map = std::get_if<MapValue>(&value->data);
            return map && (!whole || std::ranges::all_of(map->entries, [&](const auto& entry) {
                       return takes(0, entry.first) && takes(1, entry.second);
                   }));
        }
        case Kind::Tuple: {
            const auto* tuple = std::get_if<TupleValue>(&value->data);
            if (!tuple || tuple->elements.size() != test.members.size()) {
                return false;
            }
            for (std::size_t i = 0; whole && i < test.members.size(); ++i) {
                if (!takes(i, tuple->elements[i])) {
                    return false;
                }
            }
            return true;
        }
        case Kind::Optional: {
            const auto name = dispatchTypeName(value);
            if (name != names::kNoneConstructor && name != names::kJustConstructor &&
                !isVariantOf(value, names::kOptionalType)) {
                return false;
            }
            const auto* variant = std::get_if<VariantValue>(&value->data);
            return !whole || !variant || variant->args.size() != 1 ||
                   takes(0, variant->args.front());
        }
        case Kind::Record: {
            const auto* record = std::get_if<RecordValue>(&value->data);
            for (std::size_t i = 0; record && i < test.fields.size(); ++i) {
                const auto field = record->fields.find(test.fields[i]);
                if (field == record->fields.end() || !takes(i, field->second)) {
                    return false;
                }
            }
            return record != nullptr;
        }
        case Kind::Function: {
            // Arity is what separates `Block<A>` from `A -> B`. An unknown one
            // (-1: builtins, function references) passes.
            const auto* function = std::get_if<FunctionValue>(&value->data);
            return function && (function->arity < 0 || function->arity == test.arity);
        }
        case Kind::Union:
        case Kind::Intersection: {
            const bool any = test.kind == Kind::Union;
            for (std::size_t i = 0; i < test.members.size(); ++i) {
                if (takes(i, value) == any) {
                    return any;
                }
            }
            return !any;
        }
        case Kind::Again: {
            const auto enclosing = around.find(test.name);
            return enclosing == around.end() || passes(value, *enclosing->second, whole, around);
        }
    }
    return true;
}

auto Evaluator::runtimeTypeMatches(const ValuePtr& value, const ast::TypeExpr& type) const -> bool {
    // During compile-time folding, the later type checker will check the
    // source expression. A placeholder is unknown here, so a typed builder
    // function may carry it through without evaluating it.
    if (value && std::holds_alternative<PlaceholderValue>(value->data)) {
        return true;
    }
    if (const auto test = valueTestOf(type)) {
        return passes(value, *test, false);
    }
    return matchesWrittenType(value, type);
}

auto Evaluator::matchesWrittenType(const ValuePtr& value, const ast::TypeExpr& type) const -> bool {
    // A `make X<A> do ... end` sitting directly in a file-header module
    // (`module Data`) writes its own param-type annotations against the
    // record's BARE name (`other: Set<A>`), but the record's runtime
    // dispatch tag is qualified (`Data.Set`) — so a same-type overload
    // that needs `dispatchByParamType` to pick between clauses (`+`'s
    // `Set<A>` vs `[A]`) never matched either one and silently fell
    // through to `None` (kexhq/kex#229). Accept a match on the tag's own
    // last segment too, the same short-name fallback `resolveFunctionName`
    // already takes for dispatch.
    auto matchesName = [](const std::string& actual, const std::string& expected) {
        if (actual == expected) {
            return true;
        }
        const auto dot = actual.rfind('.');
        return dot != std::string::npos &&
               actual.compare(dot + 1, std::string::npos, expected) == 0;
    };
    // Without a checked program (`--no-check`, `compiled do`) a type named
    // as a value (`"42".to(Integer)`) is still the type's module value, so a
    // `Type` / `Type<T>` parameter takes one.
    auto namedTypeValue = [&](const std::string& expected) {
        return expected == kex::names::kTypeRecord && value &&
               std::holds_alternative<ModuleValue>(value->data);
    };
    // An alias standing for a type of its own name in a module (`type
    // TimeUnit = TimeUnit.TimeUnit`) names nothing the name checks above
    // have not: following it only came back to the same name, forever.
    auto selfAliased = [](const std::string& expected, const ast::TypeExpr& body) {
        const auto* name = std::get_if<ast::TypeName>(&body.kind);
        const auto* generic = std::get_if<ast::GenericType>(&body.kind);
        const auto* parts = name ? &name->parts : generic ? &generic->name.parts : nullptr;
        return parts && !parts->empty() && parts->back() == expected;
    };
    return std::visit(
        [&](const auto& node) -> bool {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, ast::TypeName>) {
                if (node.parts.empty()) {
                    return true;
                }
                const auto& expected = node.parts.back();
                // `This` in a `make` function is its receiver's type.
                if (expected == kex::names::kThisType && node.parts.size() == 1 &&
                    !m_dispatchThisType.empty()) {
                    return dispatchTypeName(value) == m_dispatchThisType;
                }
                if (expected == "Any" || (expected.size() == 1 && kex::startsUppercase(expected))) {
                    return true;
                }
                auto actual = dispatchTypeName(value);
                if (matchesName(actual, expected)) {
                    return true;
                }
                if (namedTypeValue(expected)) {
                    return true;
                }
                if (expected == "Number" && (actual == "Integer" || actual == "Float")) {
                    return true;
                }
                if (matchesName(declaredTypeName(value), expected)) {
                    return true;
                }
                // An alias is whatever it stands for: `handler: CommandHandler`
                // has to accept a closure, and `path: FilePath` a String.
                if (auto alias = m_typeAliases.find(expected);
                    alias != m_typeAliases.end() && alias->second &&
                    !selfAliased(expected, *alias->second)) {
                    return runtimeTypeMatches(value, *alias->second);
                }
                // A sized integer type takes the integers in its range
                // (kexhq/kex#1612).
                if (const auto range = sizedIntegerRange(expected)) {
                    const auto integer =
                        actual == names::kIntegerType ? asInteger(value) : std::nullopt;
                    return integer && *integer >= range->first && *integer <= range->second;
                }
                return expected == "Int" && actual == "Integer";
            } else if constexpr (std::is_same_v<T, ast::GenericType>) {
                if (node.name.parts.empty()) {
                    return true;
                }
                const auto& expected = node.name.parts.back();
                if (namedTypeValue(expected)) {
                    return true;
                }
                auto actual = dispatchTypeName(value);
                if (expected == "Optional") {
                    return actual == "None" || actual == "Just" ||
                           isVariantOf(value, names::kOptionalType);
                }
                if (matchesName(actual, expected) ||
                    matchesName(declaredTypeName(value), expected)) {
                    return true;
                }
                // An APPLIED alias stands for its right-hand side just as a bare
                // one does: `type Predicate<E> = E -> Bool` has to accept a
                // closure. Without this a `predicate: Predicate<E>` parameter
                // rejected every argument, which only surfaced once signature
                // lines began feeding overload dispatch
                // (docs/issue-free-function-overloads.md).
                if (auto alias = m_typeAliases.find(expected);
                    alias != m_typeAliases.end() && alias->second &&
                    !selfAliased(expected, *alias->second)) {
                    return runtimeTypeMatches(value, *alias->second);
                }
                return false;
            } else if constexpr (
                std::is_same_v<T, ast::FunctionType> || std::is_same_v<T, ast::BlockType>) {
                if (!value) {
                    return false;
                }
                const auto* function = std::get_if<FunctionValue>(&value->data);
                if (!function) {
                    return false;
                }
                // ARITY is what separates `Block<A>` from `A -> B` — both are
                // funs, and calling them interchangeable is how a paramless
                // `do ... end` reached a handler clause expecting an argument
                // (docs/issue-free-function-overloads.md). An unknown arity
                // (-1: builtins, function references) stays permissive.
                if (function->arity < 0) {
                    return true;
                }
                if constexpr (std::is_same_v<T, ast::BlockType>) {
                    return function->arity == static_cast<int>(node.params.size());
                } else {
                    return function->arity == declaredFunctionArity(node);
                }
            } else if constexpr (std::is_same_v<T, ast::ListType>) {
                if (!value) {
                    return false;
                }
                if (std::holds_alternative<ListValue>(value->data)) {
                    return true;
                }
                if (node.element) {
                    if (auto* element = std::get_if<ast::TypeName>(&node.element->kind);
                        element && !element->parts.empty() && element->parts.back() == "Char") {
                        return std::holds_alternative<StringValue>(value->data);
                    }
                }
                return false;
            } else if constexpr (std::is_same_v<T, ast::TupleType>) {
                return value && std::holds_alternative<TupleValue>(value->data);
            } else if constexpr (std::is_same_v<T, ast::MapType>) {
                return value && std::holds_alternative<MapValue>(value->data);
            } else if constexpr (std::is_same_v<T, ast::UnionType>) {
                return (node.left && runtimeTypeMatches(value, *node.left)) ||
                       (node.right && runtimeTypeMatches(value, *node.right));
            } else if constexpr (std::is_same_v<T, ast::IntersectionType>) {
                return node.left && node.right && runtimeTypeMatches(value, *node.left) &&
                       runtimeTypeMatches(value, *node.right);
            } else if constexpr (std::is_same_v<T, ast::RecordType>) {
                if (!value) {
                    return false;
                }
                const auto* record = std::get_if<RecordValue>(&value->data);
                if (!record) {
                    return false;
                }
                for (const auto& [name, fieldType] : node.fields) {
                    auto field = record->fields.find(name);
                    if (field == record->fields.end() || !fieldType ||
                        !runtimeTypeMatches(field->second, *fieldType)) {
                        return false;
                    }
                }
                return true;
            } else if constexpr (std::is_same_v<T, ast::OptionalType>) {
                auto actual = dispatchTypeName(value);
                return actual == "None" || actual == "Just" ||
                       isVariantOf(value, names::kOptionalType);
            } else if constexpr (std::is_same_v<T, ast::AtomType>) {
                return value && std::holds_alternative<AtomValue>(value->data);
            } else if constexpr (std::is_same_v<T, ast::GenericVar>) {
                return true;
            } else {
                return true;
            }
        },
        type.kind);
}

// A type pattern names the whole value: `items: [String]` does not match
// `["a", 1]`, whose list shape alone runtimeTypeMatches accepts
// (kexhq/kex#1011). Kept apart from it, which dispatch uses, as the BEAM's
// clause guards test only the shape.
auto Evaluator::valueHasType(const ValuePtr& value, const ast::TypeExpr& type) const -> bool {
    if (const auto test = valueTestOf(type);
        test && !(value && std::holds_alternative<PlaceholderValue>(value->data))) {
        return passes(value, *test, true);
    }
    if (!runtimeTypeMatches(value, type)) {
        return false;
    }
    const auto all = [&](const auto& values, const ast::TypeExprPtr& element) {
        return !element || std::all_of(values.begin(), values.end(), [&](const ValuePtr& item) {
            return valueHasType(item, *element);
        });
    };
    return std::visit(
        [&](const auto& node) -> bool {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, ast::ListType>) {
                const auto* list = std::get_if<ListValue>(&value->data);
                return !list || all(list->elements, node.element);
            } else if constexpr (std::is_same_v<T, ast::TupleType>) {
                const auto& elements = std::get<TupleValue>(value->data).elements;
                if (elements.size() != node.elements.size()) {
                    return false;
                }
                for (size_t i = 0; i < elements.size(); ++i) {
                    if (node.elements[i] && !valueHasType(elements[i], *node.elements[i])) {
                        return false;
                    }
                }
                return true;
            } else if constexpr (std::is_same_v<T, ast::MapType>) {
                const auto& entries = std::get<MapValue>(value->data).entries;
                return std::all_of(entries.begin(), entries.end(), [&](const auto& entry) {
                    return (!node.key || valueHasType(entry.first, *node.key)) &&
                           (!node.value || valueHasType(entry.second, *node.value));
                });
            } else if constexpr (std::is_same_v<T, ast::OptionalType>) {
                const auto* variant = std::get_if<VariantValue>(&value->data);
                return !variant || variant->args.size() != 1 || !node.inner ||
                       valueHasType(variant->args.front(), *node.inner);
            } else if constexpr (std::is_same_v<T, ast::UnionType>) {
                return (node.left && valueHasType(value, *node.left)) ||
                       (node.right && valueHasType(value, *node.right));
            } else {
                return true;
            }
        },
        type.kind);
}

// The name `type`'s own `function` is bound under, as written or by its last
// segment, or "" when it has none.
auto Evaluator::ownFunctionName(const std::string& type, const std::string& function) const
    -> std::string {
    for (const auto& spelling : {type, type.substr(type.rfind('.') + 1)}) {
        auto name = kex::mangle::qualify(spelling, function);
        if (m_functionValues.count(name) || m_env->get(name)) {
            return name;
        }
    }
    return {};
}

// The owner of the `function` a `make Type<Point>` declares, for `value` the type
// value of Point; "" for any other value, or where none declares it.
auto Evaluator::typeValueOwnerOf(const ValuePtr& value, const std::string& function) const
    -> std::string {
    const auto* type = value ? std::get_if<RecordValue>(&value->data) : nullptr;
    if (!type || type->typeName != kex::names::kTypeRecord) {
        return {};
    }
    const auto name = type->fields.find("name");
    const auto* text = name != type->fields.end() && name->second
                           ? std::get_if<StringValue>(&name->second->data)
                           : nullptr;
    if (!text) {
        return {};
    }
    auto owner = kex::mangle::typeValueOwner(text->value);
    const auto own = kex::mangle::qualify(owner, function);
    return m_functionValues.count(own) || m_env->get(own) ? owner : std::string{};
}

auto Evaluator::resolveFunctionName(
    const ValuePtr& receiver, const std::string& function, const std::vector<ValuePtr>* args) const
    -> std::string {
    // A variant is a value of the type that declares it, never of a type its
    // constructor shares the spelling with: `Number(1.5)` is no Number. Its
    // functions are found by that type, below.
    const auto* variant = std::get_if<VariantValue>(&receiver->data);
    const bool isVariant = variant != nullptr;
    std::vector<std::string> variantTypes;
    if (isVariant) {
        variantTypes.push_back(declaredTypeName(receiver));
        // A native function may name the type otherwise than its declaration.
        if (const auto parent = m_variantParent.find(variant->tag);
            parent != m_variantParent.end() && parent->second != variantTypes.front()) {
            variantTypes.push_back(parent->second);
        }
    }
    auto receiverType = isVariant ? variantTypes.front() : dispatchTypeName(receiver);
    // A type value's own functions (`make Type<Point>`) before every type's
    // (`make Type<T>`).
    if (auto owner = typeValueOwnerOf(receiver, function); !owner.empty()) {
        receiverType = std::move(owner);
    }
    // Records and their own make functions share the qualified identity.
    // Keep short-name fallback for existing generic/foreign registrations,
    // but not onto a built-in type: an `App.Number` is no Number either.
    if (const auto dot = receiverType.rfind('.'); dot != std::string::npos) {
        const auto qualified = kex::mangle::qualify(receiverType, function);
        const auto shortType = receiverType.substr(dot + 1);
        if (!m_env->get(qualified) && !m_functionValues.count(qualified) &&
            !semantic::isPrimitiveTypeName(shortType)) {
            receiverType = std::move(shortType);
            if (isVariant) {
                variantTypes.push_back(receiverType);
            }
        }
    }
    const auto supertypes =
        isVariant ? std::vector<std::string>{} : dispatchSupertypes(receiverType);
    const auto typed = isVariant ? std::string{} : kex::mangle::qualify(receiverType, function);
    const bool protocolFunction =
        std::any_of(m_traitFunctions.begin(), m_traitFunctions.end(), [&](const auto& trait) {
            return std::find(trait.second.begin(), trait.second.end(), function) !=
                   trait.second.end();
        });
    if (protocolFunction && m_functionValues.count(typed) && !args) {
        return typed;
    }

    // A required protocol function may be supplied by the trait's generic make
    // block. Keep this fallback below a concrete implementation, but make it
    // available to direct calls as well as to calls through a trait-typed
    // parameter.
    std::string protocolFallback;
    if (protocolFunction) {
        for (const auto& [traitName, functions] : m_traitFunctions) {
            if (std::find(functions.begin(), functions.end(), function) == functions.end()) {
                continue;
            }
            const auto candidate = kex::mangle::qualify(traitName, function);
            if (!m_functionValues.count(candidate)) {
                continue;
            }
            if (!protocolFallback.empty()) {
                protocolFallback.clear();
                break;
            }
            protocolFallback = candidate;
        }
    }

    // A value kind with no dispatch name of its own (a module, a function) has
    // nothing to key the name-based lookups below on — `"" + "." + function`
    // matches nothing and the import-scope search would resolve the bare name
    // to some unrelated module's function. It can still be carried by a
    // trait's generic make block, so offer that and stop.
    if (receiverType.empty()) {
        return protocolFallback.empty() ? function : protocolFallback;
    }

    // Candidates whose every clause was checked against the call's values
    // and fitted none. A type's own `to(String, format: NumberFormat)` must
    // not take `3.to(Float)` from the generic conversion: before, the
    // fallbacks below returned it anyway, and the call answered None.
    std::unordered_set<std::string> rejected;
    if (args) {
        // A definition with inline parameter annotations and no separate
        // `name : T -> U` line registers no runtime signature, so the
        // signature-based test below cannot see it. Units.SI's
        // `let to(measure: Measure, String, ...)` is exactly that shape, and
        // without this it claimed EVERY receiver: `using Units.SI` made
        // `42.to(String)`, `42.to(Integer)` and `"7".to(Integer)` all answer
        // None. Fall back to the definition's own parameter annotations.
        auto matchesDefinition = [&](const std::string& candidate) {
            auto defs = m_functionDefs.find(candidate);
            if (defs == m_functionDefs.end()) {
                return false;
            }
            const auto receiverOffset = receiverArgumentOffset(candidate, *args);
            for (const auto* def : defs->second) {
                if (!def) {
                    continue;
                }
                for (const auto& clause : def->clauses) {
                    if (clause.params.size() + receiverOffset != args->size()) {
                        continue;
                    }
                    bool allMatch = true;
                    for (size_t i = 0; i < clause.params.size(); ++i) {
                        const auto& param = clause.params[i];
                        const auto* declared = dispatchParamType(param);
                        if (!declared) {
                            // A bare type name in the clause (`let to(Rational)`)
                            // takes only that type: Rational's `Integer.to(Rational)`
                            // in the prelude took `5.to(Float)` from the generic
                            // conversion, which then answered None. Only a type
                            // argument naming another type is a misfit.
                            const auto* named =
                                param.pattern && *param.pattern
                                    ? std::get_if<ast::ConstructorPattern>(&(*param.pattern)->kind)
                                    : nullptr;
                            if (!named || !named->args.empty()) {
                                continue;
                            }
                            const auto& arg = (*args)[i + receiverOffset];
                            std::optional<std::string> given;
                            if (const auto* type = std::get_if<RecordValue>(&arg->data);
                                type && type->typeName == kex::names::kTypeRecord) {
                                if (const auto name = type->fields.find("name");
                                    name != type->fields.end()) {
                                    if (const auto* text =
                                            std::get_if<StringValue>(&name->second->data)) {
                                        given = text->value;
                                    }
                                }
                            } else if (const auto* module = std::get_if<ModuleValue>(&arg->data)) {
                                given = module->name;
                            }
                            if (given) {
                                const auto selected = m_programs.typeSelectorOf(**param.pattern);
                                const auto& wanted = selected.empty() ? named->name : selected;
                                if (*given != wanted && *given != named->name) {
                                    allMatch = false;
                                    break;
                                }
                            }
                            continue;
                        }
                        if (!runtimeTypeMatches((*args)[i + receiverOffset], *declared)) {
                            allMatch = false;
                            break;
                        }
                    }
                    if (allMatch) {
                        return true;
                    }
                }
            }
            return false;
        };
        auto matches = [&](const std::string& candidate) {
            auto found = m_runtimeSignatures.find(candidate);
            if (found == m_runtimeSignatures.end()) {
                return matchesDefinition(candidate);
            }
            for (const auto& signature : found->second) {
                const auto expectedSize =
                    signature.params.size() + (signature.receiverType.empty() ? 0 : 1);
                if (expectedSize != args->size()) {
                    continue;
                }
                size_t offset = 0;
                if (!signature.receiverType.empty()) {
                    if (isVariant || receiverType != signature.receiverType) {
                        continue;
                    }
                    offset = 1;
                }
                bool allMatch = true;
                for (size_t i = 0; i < signature.params.size(); ++i) {
                    if (!runtimeTypeMatches((*args)[i + offset], *signature.params[i])) {
                        allMatch = false;
                        break;
                    }
                }
                if (allMatch) {
                    return true;
                }
            }
            return false;
        };

        // A variant's type answers below, past the lookups by its tag. Its
        // function must still take this many arguments: `make Optional` has
        // `to(Result, ...)`, and `Just(42).to(String)` must go on to the
        // Showable default, not end in a clause that takes one more. Only
        // the count is compared; the types are the clauses' to decide.
        const auto takesCount = [&](const std::string& candidate) {
            const auto defs = m_functionDefs.find(candidate);
            if (defs == m_functionDefs.end()) {
                return true;
            }
            for (const auto* def : defs->second) {
                if (!def) {
                    continue;
                }
                for (const auto& clause : def->clauses) {
                    std::size_t required = 0;
                    for (const auto& param : clause.params) {
                        required += param.defaultValue ? 0 : 1;
                    }
                    // The receiver is a parameter of its own (`@Just(x)`) or
                    // implicit (one more argument than parameters).
                    if (args->size() >= required && args->size() <= clause.params.size() + 1) {
                        return true;
                    }
                }
            }
            return false;
        };
        for (const auto& type : variantTypes) {
            if (auto candidate = kex::mangle::qualify(type, function); !takesCount(candidate)) {
                rejected.insert(std::move(candidate));
            }
        }
        const bool typedMatches = matches(typed);
        const bool typedExists = m_env->get(typed) != nullptr || m_functionValues.count(typed) > 0;
        const bool typedHasSignatures = m_runtimeSignatures.count(typed) > 0;
        auto checkable = [&](const std::string& candidate) {
            return m_runtimeSignatures.count(candidate) > 0 || m_functionDefs.count(candidate) > 0;
        };
        // Only where a free function of that name does fit: the check does
        // not see blocks, so a lone misfit is no proof by itself.
        if (checkable(function) && matches(function)) {
            if (!typedMatches && checkable(typed)) {
                rejected.insert(typed);
            }
            for (const auto& super : supertypes) {
                if (auto candidate = kex::mangle::qualify(super, function);
                    checkable(candidate) && !matches(candidate)) {
                    rejected.insert(std::move(candidate));
                }
            }
        } else if (!typedMatches && checkable(typed)) {
            // A supertype's function that fits is proof enough too: Rational's
            // `Integer.to(Rational)` took `7.to(String, format)` from Number's
            // `to(String, format: NumberFormat)`, and answered None.
            for (const auto& super : supertypes) {
                if (const auto candidate = kex::mangle::qualify(super, function);
                    checkable(candidate) && matches(candidate)) {
                    rejected.insert(typed);
                    break;
                }
            }
        }
        std::string imported;
        for (auto scope = m_importScopes.rbegin(); scope != m_importScopes.rend(); ++scope) {
            auto origin = scope->find(function);
            if (origin == scope->end()) {
                continue;
            }
            auto candidate = kex::mangle::qualify(origin->second.module, function);
            if (matches(candidate)) {
                imported = std::move(candidate);
            }
            break;
        }
        if ((typedMatches || (protocolFunction && typedExists && !typedHasSignatures))) {
            return typed;
        }
        // A module's free function over one of the module's OWN types is
        // that type's receiver function, as on the BEAM (kexhq/kex#230):
        // `conn.close` reaches `TCP.close(connection: Conn)` for a
        // `TCP.Conn`. `using Shop.Socket` imports no member of the nested
        // `TCP`, so neither lookup above found it and the walker reported
        // "Undefined function: close for Shop.Socket.TCP.Conn". Ahead of an
        // import: the receiver's own module is the more specific answer.
        if (const auto full = isVariant ? variantTypes.front() : dispatchTypeName(receiver);
            full.rfind('.') != std::string::npos) {
            auto own = kex::mangle::qualify(full.substr(0, full.rfind('.')), function);
            if (matches(own)) {
                return own;
            }
        }
        if (!imported.empty()) {
            return imported;
        }
    }

    if (m_env->get(typed) && !rejected.count(typed)) {
        return typed;
    }

    // `make Number do ... end` covers Integer and Float. Below the concrete
    // lookup above, so a type defining the function itself still wins, and
    // above the trait fallback, since it is a real implementation.
    for (const auto& super : supertypes) {
        auto typedBySuper = kex::mangle::qualify(super, function);
        if (m_env->get(typedBySuper) && !rejected.count(typedBySuper)) {
            return typedBySuper;
        }
    }

    // A variant value is tagged with its constructor while functions are
    // registered under the parent ADT's name. This has to be tried before the
    // trait's generic make block: `make Optional<Showable>, implement:
    // Showable` is a concrete implementation and must win over the structural
    // `make Showable` default, exactly as `Date::showValue` does.
    // The value's own parent first: two types may share a constructor name
    // (the prelude's `WriteFailed(reason)` and `FS.WriteFailed(path,
    // reason)`), and `m_variantParent` keeps only the last one declared, so
    // `WriteFailed("enospc").message` ran FS.FileError's clauses and matched
    // none.
    for (const auto& type : variantTypes) {
        const auto typedByOwn = kex::mangle::qualify(type, function);
        if (m_env->get(typedByOwn) && !rejected.count(typedByOwn)) {
            return typedByOwn;
        }
    }

    if (!protocolFallback.empty()) {
        return protocolFallback;
    }

    return function;
}

auto Evaluator::isOtherModules(const FunctionValue& function) const -> bool {
    if (function.definition.empty()) {
        return false;
    }
    const auto module = kex::mangle::scopeOf(function.definition);
    for (auto scope = m_currentModule;; scope = kex::mangle::scopeOf(scope)) {
        if (scope == module) {
            return false;
        }
        if (scope.empty()) {
            return true;
        }
    }
}

auto Evaluator::autoCallZeroArgConstant(
    const std::string& name, const ValuePtr& val, const ast::Expr* reference) -> ValuePtr {
    // Only acts on user-defined Kex functions (tracked in m_functionDefs);
    // native builtins, namespace placeholders (RecordValue), and ADT
    // constructors (registered directly via m_env->define, never through
    // execFunctionDef) are absent from m_functionDefs and pass through
    // unchanged here.
    auto* func = std::get_if<FunctionValue>(&val->data);
    if (!func || !func->native) {
        return val;
    }

    // A block is none of the program's functions, whatever the name that holds
    // it: with a `foul f -> Integer` declared anywhere, the block that `each(f)`
    // passes on was called without an argument (`undefined variable: n`).
    if (func->definition.empty() && func->arity >= 0) {
        return val;
    }
    // A declared function's value says which definition it is of. Its name may be
    // another's: `~double` passed to a parameter `f` beside a declared `f`.
    // Nor is one a `using` in a module brought in found by name once the module
    // is set up: `one` in `twice(one)` was passed as a function in a module's
    // `compiled` block, where no check had decided the call (kexhq/kex#1458).
    auto defIt =
        func->definition.empty() ? m_functionDefs.end() : m_functionDefs.find(func->definition);
    if (defIt == m_functionDefs.end()) {
        defIt = m_functionDefs.find(name);
    }
    for (auto scope = m_currentModule; defIt == m_functionDefs.end() && !scope.empty();) {
        defIt = m_functionDefs.find(kex::mangle::qualify(scope, name));
        const auto dot = scope.rfind('.');
        if (dot == std::string::npos) {
            break;
        }
        scope.resize(dot);
    }
    // An IMPORTED zero-arg member lives in m_functionDefs under its owning
    // module, not under the bare or current-module key — so `using Limits`
    // followed by a bare `LIMIT` printed `<function:LIMIT>` instead of the
    // value. The import scopes say which module the name came from
    // (kexhq/kex#282).
    if (defIt == m_functionDefs.end()) {
        for (auto scope = m_importScopes.rbegin();
             defIt == m_functionDefs.end() && scope != m_importScopes.rend(); ++scope) {
            if (auto found = scope->find(name); found != scope->end()) {
                defIt = m_functionDefs.find(kex::mangle::qualify(found->second.module, name));
            }
        }
    }
    // A function the walker implements natively has no definition here
    // (`IO.printLine` under `using IO`). The checker decided whether the bare
    // name is a call of a zero-parameter overload, as BEAM reads it.
    const bool checkerCalls =
        reference && !m_programs.empty() && !m_programs.referencedConstantOf(*reference).empty();
    if ((defIt == m_functionDefs.end() || defIt->second.empty()) && !checkerCalls) {
        return val;
    }
    // Any zero-arity overload qualifies, not only the first definition: with
    // `ring(times)` declared before `ring`, a bare `ring` stayed a function
    // value here while BEAM called the zero-arity overload.
    const auto zeroArity =
        checkerCalls || std::ranges::any_of(defIt->second, [](const auto* def) {
            return def && !def->clauses.empty() && def->clauses[0].params.empty();
        });
    if (!zeroArity) {
        return val;
    }

    auto savedEnv = m_env;
    try {
        auto result = func->native({});
        if (result && !result->isNone()) {
            return result;
        }
    } catch (...) {
        // The body already ran and failed — restore the environment the
        // partial call left behind, but let the error out. Swallowing it here
        // made `boom` (a bare reference that auto-calls) silently evaluate to
        // the function value, so a failing statement looked like it succeeded
        // and the program carried on to the next one.
        m_env = savedEnv;
        throw;
    }
    return val;
}

auto Evaluator::matchPattern(const ast::Pattern& pattern, const ValuePtr& value, bool isMutable)
    -> bool {
    if (Fiber::stackExhausted()) [[unlikely]] {
        throw RuntimeError("stack overflow: pattern nested too deeply", pattern.location);
    }
    return std::visit(
        [this, &pattern, &value, isMutable](const auto& pat) -> bool {
            using T = std::decay_t<decltype(pat)>;

            if constexpr (std::is_same_v<T, ast::WildcardPattern>) {
                return true;
            } else if constexpr (std::is_same_v<T, ast::ThisPattern>) {
                // @pattern — match the inner pattern against 'this' (the value)
                if (pat.inner) {
                    return matchPattern(*pat.inner, value, isMutable);
                }
                return true;
            } else if constexpr (std::is_same_v<T, ast::VarPattern>) {
                m_env->define(pat.name, value, isMutable);
                return true;
            } else if constexpr (std::is_same_v<T, ast::TypePattern>) {
                // One the checker proved takes every value of its form asks
                // only the form (TypeChecker::formOnlyTypePatterns).
                const bool formOnly = m_programs.testsFormOnly(pattern);
                if (!pat.type || !(formOnly ? runtimeTypeMatches(value, *pat.type)
                                            : valueHasType(value, *pat.type))) {
                    return false;
                }
                if (!pat.name.empty()) {
                    m_env->define(pat.name, value, isMutable);
                }
                return true;
            } else if constexpr (std::is_same_v<T, ast::LiteralPattern>) {
                if (pat.literal.type == TokenType::Integer) {
                    // mpz_class(string) handles literal patterns too big for
                    // int64_t the same way IntLiteral evaluation does; asInteger
                    // matches against either runtime representation of Integer.
                    auto literal = mpz_class(pat.literal.value);
                    if (auto valueInt = asInteger(value)) {
                        return *valueInt == literal;
                    }
                    // A Float scrutinee matches numerically, so patterns agree
                    // with `==` — `safeDiv(_, 0)` catches a 0.0 divisor.
                    if (auto* fv = std::get_if<FloatValue>(&value->data)) {
                        return compareIntegerFloat(literal, fv->value) == 0;
                    }
                    return false;
                }
                if (pat.literal.type == TokenType::Float) {
                    const double literal = std::strtod(pat.literal.value.c_str(), nullptr);
                    if (auto* fv = std::get_if<FloatValue>(&value->data)) {
                        return fv->value == literal;
                    }
                    if (auto valueInt = asInteger(value)) {
                        return compareIntegerFloat(*valueInt, literal) == 0;
                    }
                    return false;
                }
                if (pat.literal.type == TokenType::String ||
                    pat.literal.type == TokenType::RawString) {
                    auto* sv = std::get_if<StringValue>(&value->data);
                    return sv && sv->value == pat.literal.value;
                }
                if (pat.literal.type == TokenType::Char) {
                    // Char is its own type, not a 1-character String — a
                    // char-literal pattern only matches a Char value.
                    auto* cv = std::get_if<CharValue>(&value->data);
                    auto literal = utf8::decode(pat.literal.value);
                    return cv && cv->value == (literal.empty() ? U'\0' : literal.front());
                }
                if (pat.literal.type == TokenType::True) {
                    auto* bv = std::get_if<BoolValue>(&value->data);
                    return bv && bv->value;
                }
                if (pat.literal.type == TokenType::False) {
                    auto* bv = std::get_if<BoolValue>(&value->data);
                    return bv && !bv->value;
                }
                if (pat.literal.type == TokenType::Atom) {
                    auto* av = std::get_if<AtomValue>(&value->data);
                    return av && av->name == pat.literal.value;
                }
                return false;
            } else if constexpr (std::is_same_v<T, ast::TuplePattern>) {
                if (pat.elements.empty()) {
                    return std::holds_alternative<UnitValue>(value->data);
                }
                auto* tv = std::get_if<TupleValue>(&value->data);
                if (!tv || tv->elements.size() != pat.elements.size()) {
                    return false;
                }
                for (size_t i = 0; i < pat.elements.size(); i++) {
                    if (!matchPattern(*pat.elements[i], tv->elements[i], isMutable)) {
                        return false;
                    }
                }
                return true;
            } else if constexpr (std::is_same_v<T, ast::RangePattern>) {
                auto* rv = std::get_if<RangeValue>(&value->data);
                if (!rv) {
                    return valueWithinBounds(value, pat);
                }
                auto startVal = rv->lower    ? rv->lower
                                : rv->isChar ? Value::character(static_cast<char32_t>(rv->start))
                                             : Value::integer(rv->start);
                auto endVal = rv->upper    ? rv->upper
                              : rv->isChar ? Value::character(static_cast<char32_t>(rv->end))
                                           : Value::integer(rv->end);
                if (!matchPattern(*pat.start, startVal, isMutable)) {
                    return false;
                }
                if (!matchPattern(*pat.end, endVal, isMutable)) {
                    return false;
                }
                return true;
            } else if constexpr (std::is_same_v<T, ast::ListPattern>) {
                // A list pattern matches a list, or takes a String apart into its
                // characters where the checker decided it does
                // (destructuresString): the elements bind Chars, the tail the
                // rest of the String. A String is no list either way.
                const auto fits = [&](std::size_t size) {
                    return pat.rest ? size >= pat.elements.size() : size == pat.elements.size();
                };
                if (m_programs.destructuresString(pattern)) {
                    const auto* text = std::get_if<StringValue>(&value->data);
                    if (!text) {
                        return false;
                    }
                    // Only the Chars the pattern names are decoded, and the
                    // tail is the bytes after them: decoding the whole string
                    // and encoding its tail back made a function recursing on
                    // `[c | rest]` cost a decode of everything left per Char.
                    const std::string_view bytes = text->value;
                    std::vector<char32_t> heads;
                    std::size_t at = 0;
                    while (heads.size() < pat.elements.size() && at < bytes.size()) {
                        const auto width = utf8::sequenceLength(bytes, at);
                        heads.push_back(utf8::decodeAt(bytes, at, width));
                        at += width;
                    }
                    const bool fitsHeads = heads.size() == pat.elements.size();
                    if (!fitsHeads || (!pat.rest && at < bytes.size())) {
                        return false;
                    }
                    for (size_t i = 0; i < heads.size(); i++) {
                        if (!matchPattern(
                                *pat.elements[i], Value::character(heads[i]), isMutable)) {
                            return false;
                        }
                    }
                    if (!pat.rest) {
                        return true;
                    }
                    return matchPattern(
                        **pat.rest, Value::string(std::string(bytes.substr(at))), isMutable);
                }
                const auto* list = std::get_if<ListValue>(&value->data);
                if (!list || !fits(list->elements.size())) {
                    return false;
                }
                const auto& elements = list->elements;
                for (size_t i = 0; i < pat.elements.size(); i++) {
                    if (!matchPattern(*pat.elements[i], elements[i], isMutable)) {
                        return false;
                    }
                }
                if (!pat.rest) {
                    return true;
                }
                // The tail shares the list's buffer (list_elements.hxx), so a
                // function recursing on `[h | t]` walks a list in linear time.
                return matchPattern(
                    **pat.rest, Value::sharedList(elements.drop(pat.elements.size())), isMutable);
            } else if constexpr (std::is_same_v<T, ast::ConstructorPattern>) {
                if (pat.value && (pat.isExpanded || m_programs.matchesConstant(pattern))) {
                    return valuesEqual(value, eval(*pat.value));
                }
                // Match None
                if (pat.name == "None") {
                    return value->isNone();
                }
                // A constructor of the type the checker decided, not of another
                // with one of that name.
                const auto* built = std::get_if<VariantValue>(&value->data);
                if (const auto type = m_programs.patternConstructorOf(pattern);
                    built && !type.empty() && !built->parentType.empty() &&
                    built->parentType != type) {
                    return false;
                }

                if (pat.args.empty()) {
                    // Match zero-arg variant constructors (None, Less, Fizz, ...)
                    if (auto* var = std::get_if<VariantValue>(&value->data)) {
                        if (var->tag == pat.name && var->args.empty()) {
                            return true;
                        }
                    }
                    // A bare payload constructor used as a display-prefix marker
                    // (for example `in: Mega`) is represented by its constructor
                    // function until it receives a payload. Let a nullary pattern
                    // select that marker without attempting to call it.
                    if (auto* func = std::get_if<FunctionValue>(&value->data)) {
                        if (func->name == pat.name) {
                            return true;
                        }
                    }

                    // Match type names as type patterns (for runtime type checking).
                    // These `if (holds_alternative) return true;` rather than
                    // `return holds_alternative(...)` so that e.g. a bare `Integer`
                    // expression — which resolves to the Integer::parse namespace
                    // RecordValue, not an IntValue — still falls through to the
                    // record-typeName check below instead of failing outright.
                    if (matchesTypeName(pat.name, value)) {
                        return true;
                    }
                    // Match record type name
                    if (auto* rec = std::get_if<RecordValue>(&value->data)) {
                        if (rec->typeName == pat.name) {
                            return true;
                        }
                    }
                    // Match builtin type namespaces (String, Integer, Float, ...
                    // registered as ModuleValue) — needed for the `to(String)`
                    // conversion-protocol pattern and similar type-name matches.
                    if (auto* mod = std::get_if<ModuleValue>(&value->data)) {
                        if (mod->name == pat.name) {
                            return true;
                        }
                    }
                    // A type named as a value is its `Type` record: `String` matches
                    // the record whose name is "String". A parameter the checker
                    // decided takes a type (typeSelectorOf) matches that type's
                    // identity: `Rational.Rational` for `Rational` in
                    // `module Rational`.
                    if (auto* type = std::get_if<RecordValue>(&value->data);
                        type && type->typeName == kex::names::kTypeRecord) {
                        const auto selected = m_programs.typeSelectorOf(pattern);
                        const auto& wanted = selected.empty() ? pat.name : selected;
                        if (auto name = type->fields.find("name"); name != type->fields.end()) {
                            if (auto* text = std::get_if<StringValue>(&name->second->data)) {
                                if (text->value == wanted) {
                                    return true;
                                }
                            }
                        }
                    }
                    // Match True/False as literal patterns
                    if (pat.name == "True") {
                        auto* b = std::get_if<BoolValue>(&value->data);
                        return b && b->value;
                    }
                    if (pat.name == "False") {
                        auto* b = std::get_if<BoolValue>(&value->data);
                        return b && !b->value;
                    }
                }

                // Constructor with args: Just(x), Ok(x), Error(e), Number(n), etc.
                if (auto* var = std::get_if<VariantValue>(&value->data)) {
                    if (var->tag != pat.name) {
                        return false;
                    }
                    if (var->args.size() != pat.args.size()) {
                        return false;
                    }
                    for (size_t i = 0; i < pat.args.size(); i++) {
                        if (!matchPattern(*pat.args[i], var->args[i], isMutable)) {
                            return false;
                        }
                    }
                    return true;
                }
                // RecordValue constructors for user-defined records (not ADT
                // variants). `Point(x, y)` on a record with named fields takes
                // them in declared order, as BEAM's tuple layout does
                // (kexhq/kex#789); a positional record's are named `0`, `1`, ...
                if (auto* rec = std::get_if<RecordValue>(&value->data)) {
                    if (rec->typeName != pat.name &&
                        rec->typeName != resolveRecordTypeName(pat.name)) {
                        return false;
                    }
                    if (rec->fields.size() != pat.args.size()) {
                        return false;
                    }
                    const ast::RecordDef* declared = nullptr;
                    if (auto def = m_recordDefs.find(rec->typeName); def != m_recordDefs.end()) {
                        declared = def->second;
                    }
                    for (size_t i = 0; i < pat.args.size(); i++) {
                        auto it = rec->fields.find(std::to_string(i));
                        if (it == rec->fields.end() && declared && i < declared->fields.size()) {
                            it = rec->fields.find(declared->fields[i].name);
                        }
                        if (it == rec->fields.end()) {
                            return false;
                        }
                        if (!matchPattern(*pat.args[i], it->second, isMutable)) {
                            return false;
                        }
                    }
                    return true;
                }
                return false;
            } else if constexpr (std::is_same_v<T, ast::RecordPattern>) {
                if (auto* rv = std::get_if<RecordValue>(&value->data)) {
                    // A named record pattern (`Foo { x }`) additionally asserts the
                    // value's record type; the anonymous `{ x }` matches any record.
                    if (!pat.typeName.empty() &&
                        rv->typeName != resolveRecordTypeName(pat.typeName)) {
                        return false;
                    }
                    for (const auto& field : pat.fields) {
                        auto it = rv->fields.find(field.name);
                        if (it == rv->fields.end()) {
                            return false;
                        }
                        if (field.pattern &&
                            !matchPattern(**field.pattern, it->second, isMutable)) {
                            return false;
                        }
                        if (!field.pattern) {
                            m_env->define(field.name, it->second, isMutable);
                        }
                    }
                    return true;
                }
                return false;
            } else {
                return false;
            }
        },
        pattern.kind);
}

auto Evaluator::bindPattern(
    const ast::Pattern& pattern, const ValuePtr& value, SourceLocation loc, bool isMutable)
    -> void {
    if (auto* varPat = std::get_if<ast::VarPattern>(&pattern.kind)) {
        m_env->define(varPat->name, value, isMutable);
    } else if (auto* tuplePat = std::get_if<ast::TuplePattern>(&pattern.kind)) {
        if (auto* tupleVal = std::get_if<TupleValue>(&value->data)) {
            // `let (a, _) = pair` with a tuple of three dropped the third,
            // where the BEAM reports the mismatch.
            if (tuplePat->elements.size() != tupleVal->elements.size()) {
                throw RuntimeError("pattern mismatch — got " + value->inspect(), loc);
            }
            // Delegate each element to the general matchPattern() so
            // nested patterns (e.g. `let (JsonString(key), rest) =
            // ...`, a ConstructorPattern element) bind correctly —
            // not just bare variable names.
            for (size_t i = 0; i < tuplePat->elements.size(); i++) {
                // `let (8, a) = (9, 1)` went on with `a` bound, where the
                // BEAM reports the mismatch.
                if (!matchPattern(*tuplePat->elements[i], tupleVal->elements[i], isMutable)) {
                    throw RuntimeError("pattern mismatch — got " + value->inspect(), loc);
                }
            }
        } else {
            throw RuntimeError("pattern mismatch — got " + value->inspect(), loc);
        }
    } else if (auto* recPat = std::get_if<ast::RecordPattern>(&pattern.kind)) {
        // `field.pattern` holds the rename/sub-pattern for
        // `{ "key": shortName }` or `{ field: subPattern }` — must
        // bind/recurse through it when present; only fall back to
        // `field.name` (the key itself) for the shorthand `{ name }`
        // form with no explicit pattern.
        if (auto* recVal = std::get_if<RecordValue>(&value->data)) {
            if (!recPat->typeName.empty() && recVal->typeName != recPat->typeName) {
                throw RuntimeError("pattern mismatch — expected record " + recPat->typeName, loc);
            }
            for (const auto& field : recPat->fields) {
                if (auto it = recVal->fields.find(field.name); it != recVal->fields.end()) {
                    if (field.pattern && *field.pattern) {
                        if (!matchPattern(**field.pattern, it->second, isMutable)) {
                            throw RuntimeError("pattern mismatch — got " + value->inspect(), loc);
                        }
                    } else {
                        m_env->define(field.name, it->second, isMutable);
                    }
                }
            }
        } else if (recPat->typeName.empty()) {
            // The anonymous `{ k }` form also destructures maps by key; a
            // named `Foo { k }` is record-only (maps carry no type name).
            // The key is `"k"` or, in an atom-keyed map such as
            // `{ k: 1 }`, `:k` — the string key first when a map has
            // both, as on BEAM. A missing key is a pattern mismatch
            // here, rather than a name left unbound.
            if (auto* mapVal = std::get_if<MapValue>(&value->data)) {
                for (const auto& field : recPat->fields) {
                    ValuePtr found;
                    for (const auto& [k, v] : mapVal->entries) {
                        if (auto* sk = std::get_if<StringValue>(&k->data);
                            sk && sk->value == field.name) {
                            found = v;
                            break;
                        }
                    }
                    if (!found) {
                        for (const auto& [k, v] : mapVal->entries) {
                            if (auto* ak = std::get_if<AtomValue>(&k->data);
                                ak && ak->name == field.name) {
                                found = v;
                                break;
                            }
                        }
                    }
                    if (!found) {
                        throw RuntimeError("pattern mismatch", loc);
                    }
                    if (field.pattern && *field.pattern) {
                        if (!matchPattern(**field.pattern, found, isMutable)) {
                            throw RuntimeError("pattern mismatch — got " + found->inspect(), loc);
                        }
                    } else {
                        m_env->define(field.name, found, isMutable);
                    }
                }
            }
        }
    } else if (std::holds_alternative<ast::ConstructorPattern>(pattern.kind)) {
        if (!matchPattern(pattern, value, isMutable)) {
            throw RuntimeError("pattern mismatch — got " + value->inspect(), loc);
        }
    } else if (std::get_if<ast::ListPattern>(&pattern.kind)) {
        if (!matchPattern(pattern, value, isMutable)) {
            throw RuntimeError("pattern mismatch — got " + value->inspect(), loc);
        }
    }
}

auto Evaluator::registerBuiltins() -> void {
    // Orchestrator only — each domain is implemented in its own file under
    // src/interpreter/stdlib/. Collection domains run after List because they
    // reuse selected qualified List implementations.
    registerAdtConstructors();
    registerIOBuiltins();
    registerFileBuiltins();
    registerDirectoryBuiltins();
    registerMockBuiltins();
    registerListBuiltins();
    registerStringBuiltins();
    registerBinaryBuiltins();
    registerNumberBuiltins();
    registerRegexBuiltins();
    registerStreamBuiltins();
    registerFeedBuiltins();
    registerMapBuiltins();
    registerEnvBuiltins();
    registerMathBuiltins();
    registerTimeBuiltins();
    registerTypeBuiltins();
    registerBitsBuiltins();
    registerConsoleBuiltins();
    registerTestBuiltins();
    registerProcessBuiltins();
    registerDigestBuiltins();
    registerNodeBuiltins();
    registerParserBuiltins();
    registerEvalBuiltins();
    registerNetBuiltins();
    registerKexBuiltins();

    // Kex.Intrinsic.Fun.applyItem(f, item) — auto-splat a pair into a
    // two-arg block. Backs all Enumerable HOFs (map/filter/each/etc.)
    // for Map enumeration where each item is a (K,V) tuple.
    {
        defineIntrinsic("Fun.convertTo", [this](std::vector<ValuePtr> args) -> ValuePtr {
            if (args.size() < 2) {
                return Value::none();
            }
            const auto& val = args[0];
            std::string targetName;
            if (auto* m = std::get_if<ModuleValue>(&args[1]->data)) {
                targetName = m->name;
            } else if (auto* v = std::get_if<VariantValue>(&args[1]->data)) {
                targetName = v->tag;
            }
            // A `Type` VALUE names its target too: `x.to(Type.of(y))`.
            else if (auto* r = std::get_if<RecordValue>(&args[1]->data);
                     r && r->typeName == "Type") {
                if (auto field = r->fields.find("name"); field != r->fields.end()) {
                    if (auto* n = std::get_if<StringValue>(&field->second->data)) {
                        targetName = n->value;
                    }
                }
            }
            // A distinct type converts as its backing type does, as on the
            // BEAM (kex_intrinsic_type:distinct_backing/1).
            if (!targetName.empty()) {
                targetName = semantic::expandDeclaredAliases(
                                 semantic::StructuredType{targetName, {}}, m_declaredAliases)
                                 .name;
            }

            // Optional third argument: `.to(String, radix: 16)` /
            // `.to(Integer, radix: 2)`. Only Integer <-> String is base
            // dependent; anything else with a radix is a conversion that was
            // not meant, so it fails rather than silently ignoring the base.
            if (args.size() >= 3) {
                auto radix = asInteger(args[2]);
                if (!radix || *radix < 2 || *radix > 36) {
                    return Value::none();
                }
                int base = static_cast<int>(radix->get_si());
                if (targetName == "String") {
                    auto i = asInteger(val);
                    if (!i) {
                        return Value::none();
                    }
                    return Value::just(Value::string(i->get_str(base)));
                }
                if (targetName == "Integer") {
                    auto* s = std::get_if<StringValue>(&val->data);
                    if (!s) {
                        return Value::none();
                    }
                    if (auto parsed = parseIntegerInBase(s->value, base)) {
                        return Value::just(integerResult(*parsed));
                    }
                    return Value::none();
                }
                return Value::none();
            }

            // `"ok".to(Atom)` finds an atom that already exists and never makes
            // one, as on BEAM: `Atom.from` is the creating form (kexhq/kex#797).
            if (targetName == "Atom") {
                if (auto* s = std::get_if<StringValue>(&val->data)) {
                    return atomExists(s->value) ? Value::just(Value::atom(s->value))
                                                : Value::none();
                }
                if (std::holds_alternative<AtomValue>(val->data)) {
                    return Value::just(val);
                }
                return Value::none();
            }

            // A Bool is its own; nothing else is one (no text is read as a
            // Bool). The BEAM twin is kex_intrinsic_fun:convertTo/2.
            if (targetName == names::kBoolType) {
                return std::holds_alternative<BoolValue>(val->data) ? Value::just(val)
                                                                    : Value::none();
            }

            if (targetName == "Integer") {
                if (std::holds_alternative<IntValue>(val->data) ||
                    std::holds_alternative<BigIntValue>(val->data)) {
                    return Value::just(val);
                }
                // Truncated exactly: a cast through int64_t is undefined past 2^63.
                if (auto* f = std::get_if<FloatValue>(&val->data)) {
                    return Value::just(integerFromDouble(std::trunc(f->value)));
                }
                if (auto* ch = std::get_if<CharValue>(&val->data)) {
                    return Value::just(Value::integer(static_cast<int64_t>(ch->value)));
                }
                // As Integer.parse reads it in the default culture: a sign and
                // digits, nothing else (" 42" is None), at any size. The BEAM
                // twin is kex_intrinsic_number:to_integer/1.
                if (auto* s = std::get_if<StringValue>(&val->data)) {
                    if (auto parsed = parseIntegerInBase(s->value, 10)) {
                        return Value::just(integerResult(*parsed));
                    }
                }
                return Value::none();
            }
            // A sized integer takes an Integer inside its range and answers
            // None for anything else, alike for every width. The BEAM twin
            // is kex_intrinsic_fun:convertTo/2.
            if (auto range = sizedIntegerRange(targetName)) {
                auto integer = asInteger(val);
                if (integer && *integer >= range->first && *integer <= range->second) {
                    return Value::just(integerResult(*integer));
                }
                return Value::none();
            }
            if (targetName == "Float") {
                if (std::holds_alternative<FloatValue>(val->data)) {
                    return Value::just(val);
                }
                // An Integer past the Float range has no Float (GMP gives
                // Infinity), as 1e999 has none.
                if (auto i = asInteger(val)) {
                    const double v = nearestDouble(*i);
                    return std::isfinite(v) ? Value::just(Value::floating(v)) : Value::none();
                }
                // As Float.parse reads it in the default culture (no " 5",
                // ".5" or "5."); the BEAM twin is kex_intrinsic_number:to_float/1.
                if (auto* s = std::get_if<StringValue>(&val->data)) {
                    if (auto v = parseFloatText(s->value)) {
                        return Value::just(Value::floating(*v));
                    }
                }
                return Value::none();
            }
            if (targetName == "String") {
                if (auto* binary = std::get_if<BinaryValue>(&val->data)) {
                    std::string text(binary->bytes.begin(), binary->bytes.end());
                    for (std::size_t i = 0; i < text.size();) {
                        const auto lead = static_cast<uint8_t>(text[i]);
                        const size_t width = lead < 0x80                    ? 1
                                             : lead >= 0xc2 && lead <= 0xdf ? 2
                                             : lead >= 0xe0 && lead <= 0xef ? 3
                                             : lead >= 0xf0 && lead <= 0xf4 ? 4
                                                                            : 0;
                        if (!width || i + width > text.size()) {
                            return Value::none();
                        }
                        for (size_t j = 1; j < width; ++j) {
                            if ((static_cast<uint8_t>(text[i + j]) & 0xc0) != 0x80) {
                                return Value::none();
                            }
                        }
                        if (width == 3) {
                            const auto next = static_cast<uint8_t>(text[i + 1]);
                            if ((lead == 0xe0 && next < 0xa0) || (lead == 0xed && next >= 0xa0)) {
                                return Value::none();
                            }
                        }
                        if (width == 4) {
                            const auto next = static_cast<uint8_t>(text[i + 1]);
                            if ((lead == 0xf0 && next < 0x90) || (lead == 0xf4 && next >= 0x90)) {
                                return Value::none();
                            }
                        }
                        i += width;
                    }
                    return Value::just(Value::string(std::move(text)));
                }
                return Value::just(Value::string(val->toString()));
            }
            if (targetName == "Binary") {
                if (auto* text = std::get_if<StringValue>(&val->data)) {
                    return Value::just(
                        Value::binary(
                            std::vector<uint8_t>(text->value.begin(), text->value.end())));
                }
                if (std::holds_alternative<BinaryValue>(val->data)) {
                    return Value::just(val);
                }
                return Value::none();
            }
            if (targetName == kex::names::kListType) {
                if (auto* range = std::get_if<RangeValue>(&val->data)) {
                    // Same materialization as Range.items (and the BEAM, which
                    // delegates there): chars stay chars, a reversed range is
                    // empty, and a float range is not enumerable.
                    return Value::just(Value::list(rangeElements(*range)));
                }
                if (std::holds_alternative<ListValue>(val->data)) {
                    return Value::just(val);
                }
                // Tuples convert to their elements. Records stay None: they
                // are a separate value type here, not tuples.
                if (auto* tuple = std::get_if<TupleValue>(&val->data)) {
                    return Value::just(Value::list(tuple->elements));
                }
                return Value::none();
            }
            return Value::none();
        });

        defineIntrinsic("Fun.applyItem", [this](std::vector<ValuePtr> args) -> ValuePtr {
            if (args.size() < 2) {
                return Value::none();
            }
            auto& fn = *args[0];
            // Don't splat here — pass the item as-is. The lambda wrapper
            // (line ~1094) auto-spreads a tuple into its params when the
            // param count matches, mirroring BEAM's arity-check in
            // kex_intrinsic_fun:applyItem/2. Splatting here would
            // incorrectly spread a 2-tuple into a 1-param function.
            std::vector<ValuePtr> callArgs = {args[1]};
            // Native FunctionValue — fast path.
            if (auto* nf = std::get_if<FunctionValue>(&fn.data); nf && nf->native) {
                return nf->native(callArgs);
            }
            // Named Kex function passed by reference (no native callback) —
            // call through the evaluator's normal dispatch.
            if (auto* nf = std::get_if<FunctionValue>(&fn.data)) {
                return callFunction(nf->name, std::move(callArgs), {}, {});
            }
            return Value::none();
        });

        // Kex.Intrinsic.Fun.applyIndexed(f, item, i) — the applyItem of the
        // indexed HOFs (eachIndexed/mapIndexed). The index is always the LAST
        // argument, so a 3-parameter block over a Map entry reads
        // `|k, v, i|` while a 2-parameter one reads `|entry, i|`. A
        // 1-parameter block simply ignores the extra argument, exactly as the
        // lambda wrapper does. Mirrors kex_intrinsic_fun:applyIndexed/3.
        defineIntrinsic("Fun.applyIndexed", [this](std::vector<ValuePtr> args) -> ValuePtr {
            if (args.size() < 3) {
                return Value::none();
            }
            auto& fn = *args[0];
            std::vector<ValuePtr> callArgs;
            auto* tuple = std::get_if<TupleValue>(&args[1]->data);
            int arity = -1;
            if (auto* nf = std::get_if<FunctionValue>(&fn.data)) {
                arity = nf->arity;
            }
            // Spread a tuple of ANY arity, not just a Map entry's two: the
            // block's parameters minus the trailing index have to line up with
            // the tuple's elements. A RecordValue is a distinct type here, so
            // unlike BEAM there is nothing to exclude — this is the one place
            // the walker has it easier.
            const int spreadWidth = arity - 1;
            if (spreadWidth > 1 && tuple &&
                static_cast<int>(tuple->elements.size()) == spreadWidth) {
                callArgs = tuple->elements;
                callArgs.push_back(args[2]);
            } else {
                callArgs = {args[1], args[2]};
            }
            if (auto* nf = std::get_if<FunctionValue>(&fn.data); nf && nf->native) {
                return nf->native(callArgs);
            }
            if (auto* nf = std::get_if<FunctionValue>(&fn.data)) {
                return callFunction(nf->name, std::move(callArgs), {}, {});
            }
            return Value::none();
        });
    }
}

auto Evaluator::importsOf(CapturedImports& captured) const
    -> std::shared_ptr<const Environment::Imports> {
    // m_functionDefs never loses a name, so its size says whether it has new
    // ones since the last call.
    if (!captured.names || captured.definitions == m_functionDefs.size()) {
        return captured.names;
    }
    captured.definitions = m_functionDefs.size();
    const auto defined = [&](const auto& import) { return m_functionDefs.contains(import.first); };
    if (std::ranges::any_of(*captured.names, defined)) {
        // A new table: calls still running keep the one they began with.
        auto left = *captured.names;
        std::erase_if(left, defined);
        captured.names = std::make_shared<const Environment::Imports>(std::move(left));
    }

    return captured.names;
}

auto Evaluator::pushEnv() -> void {
    m_env = std::make_shared<Environment>(m_env);
    m_importScopes.emplace_back();
    m_usingModules.emplace_back();
}

auto Evaluator::popEnv() -> void {
    if (m_env->parent()) {
        m_env = m_env->parent();
        m_importScopes.pop_back();
        m_usingModules.pop_back();
    }
}

// What a call answers when a `.try` in it failed and nothing rescued it: the
// failure as it was — `None` for an Optional's, `Error(e)` for a Result's —
// so a function declared `-> T?` never answers a Result.
auto Evaluator::wrappedSuccess(const std::string& wrapper, ValuePtr value) -> ValuePtr {
    auto wrapped = std::make_shared<Value>();
    wrapped->data = VariantValue{
        wrapper, wrapper == "Just" ? "Optional" : "Result", {std::move(value)}, {}, {}};
    return wrapped;
}

auto Evaluator::tryFailureResult(const ValuePtr& failure) -> ValuePtr {
    if (const auto* variant = std::get_if<VariantValue>(&failure->data);
        variant && variant->tag == "None" && variant->args.empty()) {
        return failure;
    }
    auto errorVal = std::make_shared<Value>();
    errorVal->data = VariantValue{"Error", "Result", {failure}, {}, {}};
    return errorVal;
}

auto Evaluator::faultScope() const -> FaultScope {
    return {
        m_env, m_importScopes.size(), m_usingModules.size(), m_typeFrames.size(), m_currentModule};
}

auto Evaluator::rescuableFault(const ProgramError& fault) -> bool {
    return !dynamic_cast<const SandboxViolation*>(&fault) &&
           !dynamic_cast<const CompileTimeEffect*>(&fault) &&
           !dynamic_cast<const EvaluationTimeout*>(&fault) &&
           !dynamic_cast<const ProcessExit*>(&fault);
}

auto Evaluator::evalLetterReceiverCall(
    const ast::Expr& decided,
    const std::vector<ast::ExprPtr>& args,
    const std::optional<ast::ExprPtr>& block) -> ValuePtr {
    const auto& call = std::get<ast::DotCall>(decided.kind);
    std::vector<ValuePtr> values;
    for (const auto& arg : args) {
        values.push_back(eval(*arg));
    }
    if (block) {
        values.push_back(eval(**block));
    }
    struct Restore {
        Evaluator& evaluator;
        std::shared_ptr<Environment> env;
        ~Restore() {
            evaluator.m_env = std::move(env);
        }
    } restore{*this, m_env};
    m_env = std::make_shared<Environment>(m_env);
    m_env->define(std::get<ast::Identifier>(call.receiver->kind).name, values[0]);
    for (std::size_t i = 0; i < call.args.size(); ++i) {
        m_env->define(std::get<ast::Identifier>(call.args[i]->kind).name, values[i + 1]);
    }

    return eval(decided);
}

auto Evaluator::writtenCall(const ast::Expr& expr) const -> bool {
    const bool call = std::visit(
        [this](const auto& node) {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, ast::FunctionCall>) {
                return !testBuiltinCalled(node).has_value();
            } else {
                return std::is_same_v<T, ast::DotCall> || std::is_same_v<T, ast::CurryExpr> ||
                       std::is_same_v<T, ast::TaggedLiteral> || std::is_same_v<T, ast::BinaryOp> ||
                       std::is_same_v<T, ast::UnaryOp>;
            }
        },
        expr.kind);
    return call && expr.location.line > 0 && !isStandardLibrarySource(expr.location.file);
}

RuntimeError::RuntimeError(const std::string& msg, SourceLocation loc)
    : RuntimeError(msg, loc, !isStandardLibrarySource(loc.file)) {}

RuntimeError::RuntimeError(const std::string& msg, SourceLocation loc, bool located)
    : ProgramError(
          located ? std::string(loc.file) + ":" + std::to_string(loc.line) + ":" +
                        std::to_string(loc.column) + ": runtime error: " + msg
                  : "runtime error: " + msg),
      m_located(located) {}

// The innermost call the program wrote (in its own source, not the stdlib's)
// that a fault passes through gives it that call's place, as BEAM does at the
// same calls (kex_intrinsic_fun:locate):
// `app.kex:3:5: runtime error: Math.sqrt: undefined result (NaN)`. Only a
// fault that names no place yet is located; a failed `assert` and what is no
// fault (a sandbox limit, a process exit) never are. Asked only on the way
// out of a fault, so a call that does not fail pays nothing.
auto Evaluator::locatedFault(const ProgramError& fault, const ast::Expr& expr) const
    -> std::optional<RuntimeError> {
    if (!rescuableFault(fault) || dynamic_cast<const AssertionFailure*>(&fault)) {
        return std::nullopt;
    }
    if (const auto* runtime = dynamic_cast<const RuntimeError*>(&fault);
        runtime && runtime->located()) {
        return std::nullopt;
    }
    if (!writtenCall(expr)) {
        return std::nullopt;
    }
    std::string_view message = fault.what();
    constexpr std::string_view unplaced = "runtime error: ";
    if (message.starts_with(unplaced)) {
        message.remove_prefix(unplaced.size());
    }
    return RuntimeError(std::string(message), expr.location);
}

// A capture (`~Math.sqrt`) is the call it stands for, written where the capture
// is: a fault of that call names the capture's place, on BEAM too
// (Lowering::locateCapture).
auto Evaluator::locatedCapture(ValuePtr capture, const ast::Expr& expr) -> ValuePtr {
    auto& native = std::get<FunctionValue>(capture->data).native;
    native = [this, call = std::move(native), &expr](std::vector<ValuePtr> args) -> ValuePtr {
        try {
            return call(std::move(args));
        } catch (const ProgramError& fault) {
            if (auto located = locatedFault(fault, expr)) {
                throw *located;
            }
            throw;
        }
    };
    return capture;
}

auto Evaluator::rescuedFault(const ProgramError& fault, const FaultScope& scope) -> ValuePtr {
    m_env = scope.env;
    if (m_importScopes.size() > scope.importScopes) {
        m_importScopes.resize(scope.importScopes);
    }
    if (m_usingModules.size() > scope.usingModules) {
        m_usingModules.resize(scope.usingModules);
    }
    if (m_typeFrames.size() > scope.typeFrames) {
        m_typeFrames.resize(scope.typeFrames);
    }
    m_currentModule = scope.module;
    return Value::string(names::unmarked(fault.what()));
}

auto Evaluator::evalRescue(
    const ast::RescueBlock& rescue, const ValuePtr& error, SourceLocation /*loc*/) -> ValuePtr {
    if (rescue.isInlineReturn) {
        throw ReturnException(eval(*rescue.inlineReturnExpr));
    }

    // Both scopes are popped on the way out of a `return` in the rescue too:
    // left pushed, the enclosing call popped the wrong one (see IfExpr).
    if (rescue.isCatchAll) {
        pushEnv();
        if (!rescue.catchAllParam.empty()) {
            m_env->define(rescue.catchAllParam, error);
        }
        ValuePtr result;
        try {
            result = evalBody(rescue.catchAllBody);
        } catch (...) {
            popEnv();
            throw;
        }
        popEnv();
        return result;
    }

    pushEnv();
    try {
        for (const auto& clause : rescue.clauses) {
            bool matched = false;
            for (const auto& pattern : clause.patterns) {
                if (matchPattern(*pattern, error)) {
                    matched = true;
                    break;
                }
            }
            if (matched) {
                if (clause.guard) {
                    auto guardVal = eval(**clause.guard);
                    if (auto* b = std::get_if<BoolValue>(&guardVal->data); b && !b->value) {
                        continue;
                    }
                }
                auto result = eval(*clause.body);
                popEnv();
                return result;
            }
        }
    } catch (...) {
        popEnv();
        throw;
    }
    popEnv();

    // No clause matched — re-throw
    throw TryException(error);
}

} // namespace kex::interpreter

namespace kex::interpreter {

// The value a type passed to a function is: the caller's own, handed on, or
// the type's name as the walker binds it (a record's token, a primitive's
// type value), what `Purse.identity` evaluates its receiver to.
auto Evaluator::typeArgumentValue(const semantic::TypeArgument& argument) -> ValuePtr {
    if (!argument.via.empty()) {
        return passedType(argument.via);
    }
    if (!argument.type) {
        return nullptr;
    }
    return m_env->get(semantic::passedTypeName(argument.type));
}

} // namespace kex::interpreter

namespace kex::interpreter {

auto Evaluator::evalTypeTest(const ValuePtr& value, const std::string& tested) const -> ValuePtr {
    std::size_t start = 0;
    while (start < tested.size()) {
        auto end = tested.find(',', start);
        if (end == std::string::npos) {
            end = tested.size();
        }
        ast::TypeName name;
        const auto written = tested.substr(start, end - start);
        for (std::size_t from = 0; from <= written.size();) {
            const auto dot = std::min(written.find('.', from), written.size());
            name.parts.push_back(written.substr(from, dot - from));
            from = dot + 1;
        }
        ast::TypeExpr type;
        type.kind = std::move(name);
        if (runtimeTypeMatches(value, type)) {
            return Value::boolean(true);
        }
        start = end + 1;
    }
    return Value::boolean(false);
}

} // namespace kex::interpreter

namespace kex::interpreter {

auto Evaluator::passedType(const std::string& letter) const -> ValuePtr {
    if (m_visibleTypeFrames == 0 || m_visibleTypeFrames > m_typeFrames.size()) {
        return nullptr;
    }
    const auto& frame = m_typeFrames[m_visibleTypeFrames - 1];
    const auto passed = frame.find(letter);
    return passed == frame.end() ? nullptr : passed->second;
}

} // namespace kex::interpreter
