// What `X.module` knows at compile time (#857, #856): the intrinsics each
// function reaches through the call graph, and, for each `X.module` the
// program writes, the module's public functions with theirs. Whether an
// intrinsic exists and is usable is the running backend's question; nothing
// here lists features or backends.
#include "analyzer.hxx"
#include "../ast/walk.hxx"
#include "../common/mangle.hxx"
#include "../common/well_known.hxx"

#include <algorithm>
#include <functional>
#include <set>
#include <tuple>

namespace kex::semantic {

namespace {

// `FS.File` of `FS.File.read(...)`, "" for a receiver that is a value.
auto modulePathOf(const ast::Expr& receiver) -> std::string {
    if (const auto* upper = std::get_if<ast::UpperIdentifier>(&receiver.kind)) {
        return upper->name;
    }
    if (const auto* call = std::get_if<ast::MethodCall>(&receiver.kind)) {
        if (call->args.empty() && call->namedArgs.empty() && !call->block &&
            !call->method.empty() && std::isupper(static_cast<unsigned char>(call->method[0])) &&
            call->receiver) {
            auto parent = modulePathOf(*call->receiver);
            if (!parent.empty()) {
                return parent + "." + call->method;
            }
        }
    }
    return {};
}

// `BEAM.lists` of `BEAM.lists.reverse(xs)`: an interop path, whose segments
// are the backend's own names, lowercase or not. "" for anything else.
auto foreignPathOf(const ast::Expr& receiver) -> std::string {
    if (const auto* upper = std::get_if<ast::UpperIdentifier>(&receiver.kind)) {
        return upper->name == names::kForeignRoot ? upper->name : std::string{};
    }
    if (const auto* call = std::get_if<ast::MethodCall>(&receiver.kind)) {
        if (call->args.empty() && call->namedArgs.empty() && !call->block && call->receiver &&
            !call->parenthesized) {
            auto parent = foreignPathOf(*call->receiver);
            if (!parent.empty()) {
                return parent + "." + call->method;
            }
        }
    }
    return {};
}

// The intrinsic a call names, as ModuleFunctionInfo::intrinsics writes it:
// `NetTLS.connect/3` for `Kex.Intrinsic.NetTLS.connect(a, b, c)`,
// `BEAM.lists.reverse/1` for an interop call; "" for any other call.
auto intrinsicCalled(const ast::MethodCall& call) -> std::string {
    if (!call.receiver) {
        return {};
    }
    const auto path = modulePathOf(*call.receiver);
    const auto arity =
        std::to_string(call.args.size() + call.namedArgs.size() + (call.block ? 1 : 0));
    if (names::isIntrinsicPath(path)) {
        // The backend's name is answered by every backend.
        if (path == names::kBackendIntrinsic && call.method == names::kBackendFunction) {
            return {};
        }
        const auto category = path.substr(path.rfind('.') + 1);
        return category + "." + call.method + "/" + arity;
    }
    if (const auto foreign = foreignPathOf(*call.receiver);
        foreign.starts_with(names::kForeignRoot + ".")) {
        return foreign + "." + call.method + "/" + arity;
    }
    return {};
}

// `match Kex.Intrinsic.Kex.backend() do ... end`: the stdlib's one way of
// reaching one backend's intrinsics only.
auto matchesOnBackend(const ast::MatchExpr& match) -> bool {
    const auto* subject =
        match.subject ? std::get_if<ast::MethodCall>(&match.subject->kind) : nullptr;
    return subject && subject->method == names::kBackendFunction && subject->receiver &&
           modulePathOf(*subject->receiver) == names::kBackendIntrinsic;
}

// The backend a clause of such a match names (`Kex.Interpreter =>`), "" for
// a wildcard or anything else.
auto backendNamedBy(const ast::MatchClause& clause) -> std::string {
    if (clause.patterns.size() != 1 || !clause.patterns.front()) {
        return {};
    }
    if (const auto* constructor =
            std::get_if<ast::ConstructorPattern>(&clause.patterns.front()->kind)) {
        return constructor->args.empty() ? constructor->name : std::string{};
    }
    return {};
}

// `entry` under `condition`: an entry with a condition of its own keeps it.
auto underCondition(const std::string& condition, const std::string& entry) -> std::string {
    if (condition.empty() || (!entry.empty() && entry.front() == '@')) {
        return entry;
    }
    return condition + entry;
}

} // namespace

auto Analyzer::computeReachedIntrinsics(const ast::Program& program) -> void {
    m_reachedIntrinsics.clear();
    std::vector<const ast::FunctionDef*> functions;
    std::unordered_map<const ast::FunctionClause*, const ast::FunctionDef*> ofClause;
    const auto addFunction = [&](const ast::FunctionDef& def) {
        functions.push_back(&def);
        for (const auto& clause : def.clauses) {
            ofClause[&clause] = &def;
        }
    };
    std::function<void(const ast::MakeDef&)> addMake = [&](const ast::MakeDef& make) {
        for (const auto& item : make.body) {
            if (const auto* fn = std::get_if<std::unique_ptr<ast::FunctionDef>>(&item); fn && *fn) {
                addFunction(**fn);
            } else if (const auto* block =
                           std::get_if<std::unique_ptr<ast::VisibilityBlock>>(&item);
                       block && *block) {
                for (const auto& inner : (*block)->items) {
                    if (const auto* innerFn =
                            std::get_if<std::unique_ptr<ast::FunctionDef>>(&inner);
                        innerFn && *innerFn) {
                        addFunction(**innerFn);
                    }
                }
            }
        }
    };
    const auto addVisibility = [&](const ast::VisibilityBlock& block) {
        for (const auto& inner : block.items) {
            if (const auto* fn = std::get_if<std::unique_ptr<ast::FunctionDef>>(&inner);
                fn && *fn) {
                addFunction(**fn);
            } else if (const auto* make = std::get_if<std::unique_ptr<ast::MakeDef>>(&inner);
                       make && *make) {
                addMake(**make);
            }
        }
    };
    const auto walkItems = [&](auto& self, const auto& items) -> void {
        for (const auto& item : items) {
            std::visit(
                [&](const auto& node) {
                    using T = std::decay_t<decltype(node)>;
                    if constexpr (std::is_same_v<T, std::unique_ptr<ast::FunctionDef>>) {
                        if (node) {
                            addFunction(*node);
                        }
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::MakeDef>>) {
                        if (node) {
                            addMake(*node);
                        }
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::VisibilityBlock>>) {
                        if (node) {
                            addVisibility(*node);
                        }
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::ModuleDef>>) {
                        if (node) {
                            self(self, node->body);
                        }
                    }
                },
                item);
        }
    };
    walkItems(walkItems, program.items);

    // Each function's own intrinsics, and the functions of this program it
    // calls, each under the backend condition the call is made in.
    const auto& selected = m_checker.selectedCallSignatures();
    std::unordered_map<
        const ast::FunctionDef*, std::set<std::pair<const ast::FunctionDef*, std::string>>>
        callees;
    for (const auto* def : functions) {
        auto& reached = m_reachedIntrinsics[def];
        auto& calls = callees[def];
        std::function<void(const ast::Expr&, const std::string&)> visit =
            [&](const ast::Expr& e, const std::string& condition) {
                if (const auto* call = std::get_if<ast::MethodCall>(&e.kind)) {
                    if (auto intrinsic = intrinsicCalled(*call); !intrinsic.empty()) {
                        reached.insert(underCondition(condition, intrinsic));
                    }
                }
                if (const auto found = selected.find(&e); found != selected.end()) {
                    const auto& signature = found->second;
                    const auto clause =
                        signature.clause ? ofClause.find(signature.clause) : ofClause.end();
                    if (clause != ofClause.end()) {
                        if (clause->second != def) {
                            calls.emplace(clause->second, condition);
                        }
                    } else {
                        for (const auto& intrinsic : signature.reachedIntrinsics) {
                            reached.insert(underCondition(condition, intrinsic));
                        }
                    }
                }
                if (const auto* match = std::get_if<ast::MatchExpr>(&e.kind);
                    match && matchesOnBackend(*match)) {
                    // Each clause under the backend it names; a wildcard after
                    // a single named one, under every other backend.
                    std::vector<std::string> named;
                    for (const auto& clause : match->clauses) {
                        auto backend = backendNamedBy(clause);
                        std::string inner = condition;
                        if (!backend.empty()) {
                            inner = onlyUnderBackend(backend);
                            named.push_back(std::move(backend));
                        } else if (named.size() == 1) {
                            inner = exceptUnderBackend(named.front());
                        }
                        if (clause.guard && *clause.guard) {
                            visit(**clause.guard, inner);
                        }
                        if (clause.body) {
                            visit(*clause.body, inner);
                        }
                    }
                    return;
                }
                ast::forEachChild(e, [&](const ast::ExprPtr& child) {
                    if (child) {
                        visit(*child, condition);
                    }
                });
            };
        for (const auto& clause : def->clauses) {
            for (const auto& expr : clause.body) {
                if (expr) {
                    visit(*expr, "");
                }
            }
        }
    }
    // What a callee reaches, its caller reaches, under the call's condition.
    for (bool spread = true; spread;) {
        spread = false;
        for (const auto& [def, called] : callees) {
            auto& mine = m_reachedIntrinsics[def];
            for (const auto& [callee, condition] : called) {
                const auto theirs = m_reachedIntrinsics[callee];
                for (const auto& intrinsic : theirs) {
                    if (mine.insert(underCondition(condition, intrinsic)).second) {
                        spread = true;
                    }
                }
            }
        }
    }
}

auto Analyzer::collectModuleInfos(const ast::Program& program) -> void {
    m_moduleInfos.clear();
    const auto& calls = m_checker.moduleInfoCalls();
    if (calls.empty()) {
        return;
    }
    // This program's modules, each with its public functions in source order.
    std::unordered_map<std::string, std::vector<const ast::FunctionDef*>> local;
    const auto walkItems = [&](auto& self, const auto& items, const std::string& path) -> void {
        for (const auto& item : items) {
            std::visit(
                [&](const auto& node) {
                    using T = std::decay_t<decltype(node)>;
                    if constexpr (std::is_same_v<T, std::unique_ptr<ast::FunctionDef>>) {
                        if (node && !path.empty()) {
                            local[path].push_back(node.get());
                        }
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::VisibilityBlock>>) {
                        if (node && node->isPublic && !path.empty()) {
                            for (const auto& inner : node->items) {
                                if (const auto* fn =
                                        std::get_if<std::unique_ptr<ast::FunctionDef>>(&inner);
                                    fn && *fn) {
                                    local[path].push_back(fn->get());
                                }
                            }
                        }
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::ModuleDef>>) {
                        if (node) {
                            const auto qualified = ast::nestedModulePath(path, node->name);
                            local[qualified];
                            self(self, node->body, qualified);
                        }
                    }
                },
                item);
        }
    };
    walkItems(walkItems, program.items, "");

    for (const auto& [call, path] : calls) {
        ModuleInfo info;
        info.name = path;
        if (const auto found = local.find(path); found != local.end()) {
            for (const auto* def : found->second) {
                const auto reached = reachedIntrinsicsOf(*def);
                const auto* signatures = m_checker.functionSignatures(def);
                if (!signatures || signatures->empty()) {
                    continue;
                }
                for (const auto& signature : *signatures) {
                    info.functions.push_back(
                        {def->name, static_cast<int>(signature.params.size()),
                         m_checker.displaySignature(def->name, signature), reached});
                }
            }
        } else if (m_importedInterfaces) {
            auto module = m_importedInterfaces->modules.find(path);
            if (module == m_importedInterfaces->modules.end()) {
                module = m_importedInterfaces->modules.find(names::moduleAtom(path));
            }
            if (module != m_importedInterfaces->modules.end()) {
                for (const auto& [name, overloads] : module->second.exports.get()) {
                    for (const auto& function : overloads) {
                        if (function.isConstructor || function.isReceiverMethod) {
                            continue;
                        }
                        info.functions.push_back(
                            {name, static_cast<int>(function.signature.params.size()),
                             m_checker.displaySignature(name, function.signature),
                             function.signature.reachedIntrinsics});
                    }
                }
            }
        }
        // One order on every backend, whatever order the tables keep.
        std::stable_sort(
            info.functions.begin(), info.functions.end(), [](const auto& a, const auto& b) {
                return std::tie(a.name, a.arity, a.signature) <
                       std::tie(b.name, b.arity, b.signature);
            });
        info.functions.erase(
            std::unique(
                info.functions.begin(), info.functions.end(),
                [](const auto& a, const auto& b) {
                    return a.name == b.name && a.arity == b.arity && a.signature == b.signature;
                }),
            info.functions.end());
        m_moduleInfos.emplace(call, std::move(info));
    }
}

} // namespace kex::semantic

namespace kex::semantic {

namespace {

// The program's functions and `main` blocks, each with the name a message
// calls it by.
struct Body {
    std::string caller;
    SourceLocation location;
    std::vector<const std::vector<ast::ExprPtr>*> sequences;
};

auto bodiesOf(const ast::Program& program) -> std::vector<Body> {
    std::vector<Body> bodies;
    const auto addFunction = [&](const ast::FunctionDef& def) {
        Body body{def.name, def.location, {}};
        for (const auto& clause : def.clauses) {
            body.sequences.push_back(&clause.body);
            if (clause.rescue) {
                body.sequences.push_back(&clause.rescue->catchAllBody);
            }
        }
        bodies.push_back(std::move(body));
    };
    const auto addMake = [&](const ast::MakeDef& make) {
        for (const auto& item : make.body) {
            if (const auto* fn = std::get_if<std::unique_ptr<ast::FunctionDef>>(&item); fn && *fn) {
                addFunction(**fn);
            } else if (const auto* block =
                           std::get_if<std::unique_ptr<ast::VisibilityBlock>>(&item);
                       block && *block) {
                for (const auto& inner : (*block)->items) {
                    if (const auto* innerFn =
                            std::get_if<std::unique_ptr<ast::FunctionDef>>(&inner);
                        innerFn && *innerFn) {
                        addFunction(**innerFn);
                    }
                }
            }
        }
    };
    const auto walkItems = [&](auto& self, const auto& items) -> void {
        for (const auto& item : items) {
            std::visit(
                [&](const auto& node) {
                    using T = std::decay_t<decltype(node)>;
                    if (!node) {
                        return;
                    }
                    if constexpr (std::is_same_v<T, std::unique_ptr<ast::FunctionDef>>) {
                        addFunction(*node);
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::MakeDef>>) {
                        addMake(*node);
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::MainBlock>>) {
                        bodies.push_back({"main", node->location, {&node->body}});
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::VisibilityBlock>>) {
                        for (const auto& inner : node->items) {
                            if (const auto* fn =
                                    std::get_if<std::unique_ptr<ast::FunctionDef>>(&inner);
                                fn && *fn) {
                                addFunction(**fn);
                            } else if (const auto* make =
                                           std::get_if<std::unique_ptr<ast::MakeDef>>(&inner);
                                       make && *make) {
                                addMake(**make);
                            }
                        }
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::ModuleDef>>) {
                        self(self, node->body);
                    }
                },
                item);
        }
    };
    walkItems(walkItems, program.items);
    return bodies;
}

} // namespace

auto Analyzer::unsupportedCalls(const ast::Program& program, const BackendTable& table) const
    -> std::vector<UnsupportedCall> {
    std::vector<UnsupportedCall> found;
    const auto& selected = m_checker.selectedCallSignatures();
    const auto& resolved = m_checker.resolvedCalls();
    const auto& called = m_checker.calledModules();
    const auto& infos = m_checker.moduleInfoCalls();
    const auto& supports = m_checker.supportsCalls();
    const auto isEntryFile = [&](std::string_view file) {
        return std::find(m_entryFiles.begin(), m_entryFiles.end(), file) != m_entryFiles.end();
    };
    std::unordered_map<const ast::FunctionClause*, const ast::FunctionDef*> localClauses;
    for (const auto& [def, _] : m_reachedIntrinsics) {
        for (const auto& clause : def->clauses) {
            localClauses[&clause] = def;
        }
    }
    // The module described by a literal `X.module`, "" for anything else.
    const auto describedModule = [&](const ast::Expr& e) -> std::string {
        const auto* call = std::get_if<ast::MethodCall>(&e.kind);
        if (!call || call->method != names::kModuleMember) {
            return {};
        }
        const auto info = infos.find(call);
        return info == infos.end() ? std::string{} : info->second;
    };
    // What a condition, when true, guarantees: `X` for `X.module.supported?`,
    // `X.f` for `X.module.supports?(&.f)`, both sides of an `&&`.
    std::function<std::vector<std::string>(const ast::Expr&)> guardOf =
        [&](const ast::Expr& e) -> std::vector<std::string> {
        if (const auto* binary = std::get_if<ast::BinaryOp>(&e.kind);
            binary && binary->op == TokenType::AmpAmp && binary->left && binary->right) {
            auto covers = guardOf(*binary->left);
            auto right = guardOf(*binary->right);
            covers.insert(covers.end(), right.begin(), right.end());
            return covers;
        }
        const auto* call = std::get_if<ast::MethodCall>(&e.kind);
        if (!call || !call->receiver) {
            return {};
        }
        const auto module = describedModule(*call->receiver);
        if (module.empty()) {
            return {};
        }
        if (call->method == "supported?" && call->args.empty()) {
            return {module};
        }
        if (const auto name = supports.find(call); name != supports.end()) {
            return {module + "." + name->second};
        }
        return {};
    };
    // What a condition, when false, guarantees: `!g`, and `!a || !b`.
    std::function<std::vector<std::string>(const ast::Expr&)> refutedGuardOf =
        [&](const ast::Expr& e) -> std::vector<std::string> {
        if (const auto* unary = std::get_if<ast::UnaryOp>(&e.kind);
            unary && unary->op == TokenType::Bang && unary->operand) {
            return guardOf(*unary->operand);
        }
        if (const auto* binary = std::get_if<ast::BinaryOp>(&e.kind);
            binary && binary->op == TokenType::PipePipe && binary->left && binary->right) {
            auto covers = refutedGuardOf(*binary->left);
            auto right = refutedGuardOf(*binary->right);
            covers.insert(covers.end(), right.begin(), right.end());
            return covers;
        }
        return {};
    };
    // `if !X.module.supported? ... return ... end`: what follows runs only
    // when the guard holds.
    const auto leavesEarly = [&](const ast::IfExpr& node) {
        return !node.elseBody && node.elifs.empty() && !node.letPattern && !node.thenBody.empty() &&
               node.thenBody.back() &&
               std::holds_alternative<ast::ReturnExpr>(node.thenBody.back()->kind);
    };
    using Covers = std::set<std::string>;
    // A capability substituted by `with`, as a cover.
    static constexpr std::string_view kSubstituted = "with ";
    for (const auto& body : bodiesOf(program)) {
        if (!isEntryFile(body.location.file)) {
            continue;
        }
        std::function<void(const ast::Expr&, const Covers&)> visit;
        // Calls whose answer is examined where it is made: a `match` subject,
        // a receiver (`.error?`, `.or`), a `let`.
        std::unordered_set<const ast::Expr*> examined;
        const auto visitSequence = [&](const std::vector<ast::ExprPtr>& sequence, Covers covers) {
            for (const auto& expr : sequence) {
                if (!expr) {
                    continue;
                }
                visit(*expr, covers);
                if (const auto* node = std::get_if<ast::IfExpr>(&expr->kind);
                    node && node->condition && leavesEarly(*node)) {
                    for (auto& cover : refutedGuardOf(*node->condition)) {
                        covers.insert(std::move(cover));
                    }
                }
            }
        };
        const auto judgeCall = [&](const ast::Expr& e, const Covers& covers) {
            std::string module;
            std::string name;
            std::vector<std::string> reached;
            bool interop = false;
            bool answersResult = false;
            if (const auto* call = std::get_if<ast::MethodCall>(&e.kind)) {
                name = call->method;
                if (auto intrinsic = intrinsicCalled(*call);
                    intrinsic.starts_with(names::kForeignRoot + ".")) {
                    interop = true;
                    module = intrinsic.substr(0, intrinsic.rfind('.'));
                    reached.push_back(std::move(intrinsic));
                } else if (const auto target = resolved.find(call); target != resolved.end()) {
                    module = target->second.sourceModule;
                }
            } else if (const auto* call = std::get_if<ast::FunctionCall>(&e.kind)) {
                name = call->name;
                if (const auto target = called.find(&e); target != called.end()) {
                    module = target->second;
                }
            } else {
                return;
            }
            if (!interop) {
                const auto signature = selected.find(&e);
                if (signature == selected.end()) {
                    return;
                }
                const auto local = signature->second.clause
                                       ? localClauses.find(signature->second.clause)
                                       : localClauses.end();
                if (local != localClauses.end()) {
                    // The program's own function: its body is judged itself.
                    if (isEntryFile(local->second->location.file)) {
                        return;
                    }
                    const auto mine = m_reachedIntrinsics.find(local->second);
                    reached.assign(mine->second.begin(), mine->second.end());
                } else {
                    reached = signature->second.reachedIntrinsics;
                }
                if (const auto& result = signature->second.result) {
                    const auto* named = std::get_if<NamedType>(&result->kind);
                    answersResult = named && named->name == names::kResultType;
                }
            }
            if (reached.empty()) {
                return;
            }
            const auto verdict = judgeReached(table, reached);
            if (verdict.availability != Availability::Unsupported) {
                return;
            }
            // Inside `with X = substitute do ... end` the substitute answers.
            const bool substituted =
                std::any_of(covers.begin(), covers.end(), [&](const auto& cover) {
                    if (!cover.starts_with(kSubstituted)) {
                        return false;
                    }
                    const auto written = cover.substr(kSubstituted.size());
                    return module == written || module.ends_with("." + written);
                });
            const bool guarded =
                substituted || covers.contains(module) || covers.contains(module + "." + name);
            found.push_back(
                {e.location, body.caller, module, name, table.spokenName, verdict.cause,
                 verdict.reason, guarded, interop, answersResult && examined.contains(&e)});
        };
        visit = [&](const ast::Expr& e, const Covers& covers) {
            if (const auto* node = std::get_if<ast::IfExpr>(&e.kind)) {
                if (node->condition) {
                    visit(*node->condition, covers);
                }
                auto inside = covers;
                if (node->condition && !node->letPattern) {
                    for (auto& cover : guardOf(*node->condition)) {
                        inside.insert(std::move(cover));
                    }
                }
                visitSequence(node->thenBody, inside);
                for (const auto& [condition, branch] : node->elifs) {
                    if (condition) {
                        visit(*condition, covers);
                    }
                    visitSequence(branch, covers);
                }
                if (node->elseBody) {
                    visitSequence(*node->elseBody, covers);
                }
                return;
            }
            if (const auto* node = std::get_if<ast::WithExpr>(&e.kind)) {
                if (node->value) {
                    visit(*node->value, covers);
                }
                auto inside = covers;
                inside.insert(std::string(kSubstituted) + node->capability.dotted());
                visitSequence(node->body, inside);
                return;
            }
            judgeCall(e, covers);
            if (const auto* node = std::get_if<ast::MatchExpr>(&e.kind); node && node->subject) {
                examined.insert(node->subject.get());
            } else if (const auto* call = std::get_if<ast::MethodCall>(&e.kind);
                       call && call->receiver) {
                examined.insert(call->receiver.get());
            } else if (const auto* let = std::get_if<ast::LetExpr>(&e.kind); let && let->value) {
                examined.insert(let->value.get());
            }
            ast::forEachChild(e, [&](const ast::ExprPtr& child) {
                if (child) {
                    visit(*child, covers);
                }
            });
        };
        for (const auto* sequence : body.sequences) {
            visitSequence(*sequence, {});
        }
    }
    return found;
}

auto Analyzer::warnUnsupportedCalls(const ast::Program& program) -> void {
    for (const auto* table : m_targetBackends) {
        if (!table) {
            continue;
        }
        for (const auto& call : unsupportedCalls(program, *table)) {
            // An interop call is written for its backend on purpose; a Result
            // examined where it is made gets Error(UnsupportedBackend) and
            // deals with it as with any error.
            if (call.guarded || call.interop || call.handled) {
                continue;
            }
            m_diagnostics.push_back(makeDiagnostic(
                Diagnostic::Level::Warning, diag::Code::UnsupportedOnBackend, call.location,
                {{"caller", call.caller},
                 {"function", call.module.empty() ? call.name : call.module + "." + call.name},
                 {"backend", call.backend},
                 {"reason", call.reason},
                 {"module", call.module},
                 {"name", call.name}}));
        }
    }
}

} // namespace kex::semantic
