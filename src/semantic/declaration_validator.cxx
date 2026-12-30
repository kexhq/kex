#include "declaration_validator.hxx"

#include "../ast/function_groups.hxx"
#include "../ast/pattern_names.hxx"
#include "../ast/type_text.hxx"
#include "../ast/walk.hxx"
#include "../common/runtime_dir.hxx"
#include "../common/type_def_utils.hxx"
#include "../common/well_known.hxx"
#include "analyzer.hxx"
#include "imported_interfaces.hxx"
#include "traits.hxx"
#include "types.hxx"
#include <algorithm>
#include <unordered_map>
#include <tuple>
#include <unordered_set>
#include <utility>

namespace kex::semantic {
namespace {

class DeclarationValidator {
public:
    DeclarationValidator(const TraitRegistry& traits, std::vector<Diagnostic>& diagnostics)
        : traits(traits), diagnostics(diagnostics) {}

    auto validate(const ast::Program& program) -> void {
        collect(program.items);
        walk(program.items);
        reportUndefinedMakeContracts();
        gatherScopeSignatures(program.items, "");
        reportUndefinedSignatures();
    }

private:
    const TraitRegistry& traits;
    std::vector<Diagnostic>& diagnostics;
    // Every function name DEFINED for a `make` target, gathered across the whole
    // program: one type's functions may be split over several `make` blocks, so
    // a contract is only unimplemented if no block for that target defines it.
    std::unordered_map<std::string, std::unordered_set<std::string>> makeDefinitions;
    // Fields the target's `record` declares, keyed the same way.
    std::unordered_map<std::string, std::unordered_set<std::string>> recordFieldNames;
    struct MakeContract {
        std::string target;
        std::string name;
        SourceLocation location;
        // `a : String` rather than `a :> String` — no receiver arrow. The
        // spelling someone reaches for when they mean a record FIELD.
        bool plainColon;
        // …and its type is not a function either, so a field is exactly what
        // it looks like.
        bool fieldTyped;
        std::vector<std::string> implementedTraits;
    };
    std::vector<MakeContract> makeContracts;
    // The signatures written at the top level or in a module, and the functions
    // defined there, keyed by the module ("" for the top level). A signature is
    // a promise of a function in its own scope: `check : Integer -> Integer`
    // with no `let check` checked clean, every call to it type-checked against
    // the signature, and both backends then failed with `undefined function`.
    struct ScopeSignatures {
        std::vector<std::pair<std::string, SourceLocation>> declared;
        std::unordered_set<std::string> defined;
        // A `compiled do` block can define names the source never spells.
        bool generates = false;
    };
    std::unordered_map<std::string, ScopeSignatures> scopeSignatures;

    template <typename Items>
    auto gatherScopeSignatures(const Items& items, const std::string& scope) -> void {
        for (const auto& item : items) {
            std::visit(
                [&](const auto& node) {
                    using T = std::decay_t<decltype(node)>;
                    if (!node) {
                        return;
                    }
                    if constexpr (std::is_same_v<T, std::unique_ptr<ast::TypeAnnotation>>) {
                        scopeSignatures[scope].declared.emplace_back(node->name, node->location);
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::FunctionDef>>) {
                        scopeSignatures[scope].defined.insert(node->name);
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::MainBlock>>) {
                        // A top-level `let label = "x"` is a synthetic main block.
                        if (node->synthetic && !node->isExplicitMain) {
                            gatherBoundNames(*node, scopeSignatures[scope].defined);
                        }
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::CompiledBlock>>) {
                        scopeSignatures[scope].generates = true;
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::VisibilityBlock>>) {
                        gatherScopeSignatures(node->items, scope);
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::ModuleDef>>) {
                        // A module may be reopened: its blocks share one scope.
                        gatherScopeSignatures(
                            node->body, scope.empty() ? node->name : scope + "." + node->name);
                    }
                },
                item);
        }
    }

    static auto
    gatherBoundNames(const ast::MainBlock& block, std::unordered_set<std::string>& defined)
        -> void {
        std::vector<std::string> names;
        for (const auto& statement : block.body) {
            if (!statement) {
                continue;
            }
            if (const auto* let = std::get_if<ast::LetExpr>(&statement->kind);
                let && let->pattern) {
                ast::collectPatternNames(*let->pattern, names);
            } else if (const auto* var = std::get_if<ast::VarExpr>(&statement->kind);
                       var && var->pattern) {
                ast::collectPatternNames(*var->pattern, names);
            }
        }
        defined.insert(names.begin(), names.end());
    }

    auto reportUndefinedSignatures() -> void {
        std::vector<std::pair<std::string, SourceLocation>> undefined;
        for (const auto& [_, scope] : scopeSignatures) {
            if (scope.generates) {
                continue;
            }
            for (const auto& [name, location] : scope.declared) {
                // The standard library declares what the runtime provides.
                if (!scope.defined.count(name) && !isStandardLibrarySource(location.file)) {
                    undefined.emplace_back(name, location);
                }
            }
        }
        // In source order, not the order the scopes happen to hash in.
        std::sort(undefined.begin(), undefined.end(), [](const auto& a, const auto& b) {
            return std::tie(a.second.file, a.second.line, a.second.column) <
                   std::tie(b.second.file, b.second.line, b.second.column);
        });
        for (const auto& [name, location] : undefined) {
            diagnostics.push_back(makeDiagnostic(
                Diagnostic::Level::Error, diag::Code::SignatureUndefined, location,
                {{"name", name}}));
        }
    }

    template <typename Items>
    auto collect(const Items& items) -> void {
        for (const auto& item : items) {
            std::visit(
                [&](const auto& node) {
                    using T = std::decay_t<decltype(node)>;
                    if (!node) {
                        return;
                    }
                    if constexpr (
                        std::is_same_v<T, std::unique_ptr<ast::RecordDef>> ||
                        std::is_same_v<T, std::unique_ptr<ast::TypeDef>>) {
                        if constexpr (std::is_same_v<T, std::unique_ptr<ast::RecordDef>>) {
                            for (const auto& field : node->fields) {
                                recordFieldNames[node->name].insert(field.name);
                            }
                        }
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::ModuleDef>>) {
                        collect(node->body);
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::MakeDef>>) {
                        gatherMakeContracts(*node);
                        collect(node->body);
                    } else if constexpr (
                        std::is_same_v<T, std::unique_ptr<ast::VisibilityBlock>> ||
                        std::is_same_v<T, std::unique_ptr<ast::CompiledBlock>>) {
                        collect(node->items);
                    }
                },
                item);
        }
    }

    // A `make` body holds FUNCTIONS and their contracts — `record` is where
    // fields are declared (grammar.ebnf's `make_item`). A contract nothing
    // defines is therefore a promise the type does not keep, and the
    // field-shaped spelling is the mistake that produces one by accident:
    // `make T do a: String end` ran on the walker (which answered the read
    // from the record literal) and emitted a tuple with no layout on BEAM,
    // where dispatch then failed with `undef`. Neither backend said anything.
    auto gatherMakeContracts(const ast::MakeDef& def) -> void {
        const auto targets = kex::makeTargetNames(def.target);
        if (targets.empty()) {
            return;
        }
        // A `make A | B` block defines its functions for every target it names.
        auto define = [&](const std::string& function) {
            for (const auto& target : targets) {
                makeDefinitions[target].insert(function);
            }
        };
        for (const auto& item : def.body) {
            std::visit(
                [&](const auto& node) {
                    using T = std::decay_t<decltype(node)>;
                    if (!node) {
                        return;
                    }
                    if constexpr (std::is_same_v<T, std::unique_ptr<ast::FunctionDef>>) {
                        define(node->name);
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::VisibilityBlock>>) {
                        for (const auto& inner : node->items) {
                            if (const auto* fn =
                                    std::get_if<std::unique_ptr<ast::FunctionDef>>(&inner);
                                fn && *fn) {
                                define((*fn)->name);
                            }
                        }
                    }
                },
                item);
        }
        for (const auto& item : def.body) {
            const auto* ann = std::get_if<std::unique_ptr<ast::TypeAnnotation>>(&item);
            if (!ann || !*ann) {
                continue;
            }
            // A slot's `::>` with no clauses is the checker's to report
            // (checkServingDeclarations), with what to write instead.
            if (def.isServing && (*ann)->implicitFrom) {
                continue;
            }
            const bool plainColon = !(*ann)->implicitThis && !(*ann)->implicitFrom;
            const bool fieldTyped =
                (*ann)->type && !std::holds_alternative<ast::FunctionType>((*ann)->type->kind);
            makeContracts.push_back(
                {targets.front(), (*ann)->name, (*ann)->location, plainColon, fieldTyped,
                 def.implements});
        }
    }

    auto reportUndefinedMakeContracts() -> void {
        for (const auto& contract : makeContracts) {
            auto defined = makeDefinitions.find(contract.target);
            if (defined != makeDefinitions.end() && defined->second.count(contract.name)) {
                continue;
            }
            // An implemented trait may supply the body, in which case the
            // block declares what it inherits rather than what it owes.
            const bool fromTrait = std::any_of(
                contract.implementedTraits.begin(), contract.implementedTraits.end(),
                [&](const std::string& name) {
                    const auto* definition = traits.lookup(name);
                    return definition &&
                           std::any_of(
                               definition->requiredFunctions.begin(),
                               definition->requiredFunctions.end(), [&](const auto& required) {
                                   return required.name == contract.name;
                               });
                });
            if (fromTrait) {
                continue;
            }
            // A `:>` contract with no body in sight is the stdlib's normal
            // way of declaring a function the RUNTIME provides — `collect :>
            // (X -> Y?) -> [Y]` on `make List` has no Kex definition and
            // never will. Nothing provides one anywhere else: `shout :>
            // String -> String` in a program's own `make User` checked clean
            // and was undefined at run time (kexhq/kex#795).
            if (!contract.plainColon) {
                if (!isStandardLibrarySource(contract.location.file)) {
                    diagnostics.push_back(makeDiagnostic(
                        Diagnostic::Level::Error, diag::Code::MakeSignatureUndefined,
                        contract.location, {{"name", contract.name}}));
                }
                continue;
            }
            auto fields = recordFieldNames.find(contract.target);
            const auto code =
                !contract.fieldTyped ? diag::Code::MakeContractUndefined
                : fields != recordFieldNames.end() && fields->second.count(contract.name)
                    ? diag::Code::MakeContractRepeatsField
                    : diag::Code::MakeContractFieldTyped;
            diag::Args args = {{"name", contract.name}};
            if (code != diag::Code::MakeContractUndefined) {
                args.emplace_back("record", contract.target);
            }
            diagnostics.push_back(
                makeDiagnostic(Diagnostic::Level::Error, code, contract.location, std::move(args)));
        }
    }

    // `new` is the next-state binding, at any depth: a function, a `make`
    // function or a trait's default.
    auto function(const ast::FunctionDef& def) -> void {
        if (def.name == "new" && !def.isFoul) {
            diagnostics.push_back(
                makeDiagnostic(Diagnostic::Level::Error, diag::Code::NewIsReserved, def.location));
        }
    }

    // Every BEAM module has a `module_info/0` and a `module_info/1` of its
    // own: a second one crashed erlc (kexhq/kex#1380). `values` counts the
    // receiver in a `make` block or a trait.
    auto moduleInfo(const ast::FunctionDef& def, bool function) -> void {
        if (def.name != "module_info") {
            return;
        }
        for (const auto& clause : def.clauses) {
            const auto values = function ? ast::makeFunctionArity(clause) : clause.params.size();
            if (values <= 1) {
                diagnostics.push_back(makeDiagnostic(
                    Diagnostic::Level::Error, diag::Code::ModuleInfoIsReserved, def.location));
                return;
            }
        }
    }

    // `This` names the receiver's type, which `owner` has none of.
    auto refuseThis(const ast::TypeExprPtr& type, const std::string& owner) -> void {
        if (!type) {
            return;
        }
        ast::forEachTypeExpr(*type, [&](const ast::TypeExpr& part) {
            const auto* named = std::get_if<ast::TypeName>(&part.kind);
            if (named && named->parts.size() == 1 && named->parts.front() == names::kThisType) {
                diagnostics.push_back(makeDiagnostic(
                    Diagnostic::Level::Error, diag::Code::ThisTypeWithoutReceiver, part.location,
                    {{"name", owner}}));
            }
        });
    }

    // `let short([x | _])` after `let short(@[])`: the first pattern is an
    // argument, where a clause beside it matches the receiver.
    auto refuseMissingAt(const ast::FunctionDef& def) -> void {
        for (const auto& clause : def.clauses) {
            if (clause.missesReceiverAt) {
                diagnostics.push_back(makeDiagnostic(
                    Diagnostic::Level::Error, diag::Code::ReceiverPatternWithoutAt,
                    (*clause.params.front().pattern)->location, {{"name", def.name}}));
            }
        }
    }

    // `let f(x: Integer) = 2` after `let f(x: Integer) = 1`: a clause whose
    // parameters an earlier one takes with the same types and nothing but
    // names, so every call it could answer the earlier one answers first. A
    // function clause has no guard, so names alone take every value
    // (kexhq/kex#1378). One with another result type is KEXET-0527's.
    auto refuseShadowedClauses(const ast::FunctionDef& def) -> void {
        const auto takesAnything = [](const ast::Param& param) {
            return !param.pattern || !*param.pattern ||
                   std::holds_alternative<ast::VarPattern>((*param.pattern)->kind) ||
                   std::holds_alternative<ast::WildcardPattern>((*param.pattern)->kind);
        };
        // What a parameter takes: its written type, or, when it has none,
        // the standalone signature line its clause follows (`connect :
        // Endpoint -> …` above `foul connect(endpoint)`). Two untyped
        // clauses under different lines are different overloads.
        const auto parameterKey = [](const ast::FunctionClause& clause, const ast::Param& param) {
            using Key = std::pair<std::string, const ast::TypeAnnotation*>;
            return param.type && *param.type
                       ? Key{ast::typeText(**param.type, ast::TypeSpelling::Dispatch), nullptr}
                       : Key{{}, clause.signature};
        };
        const auto writtenResult = [](const ast::FunctionClause& clause) {
            return clause.returnAnnotation && *clause.returnAnnotation
                       ? ast::typeText(**clause.returnAnnotation, ast::TypeSpelling::Dispatch)
                       : std::string{};
        };
        const auto sameParameters = [&](const ast::FunctionClause& a,
                                        const ast::FunctionClause& b) {
            if (a.params.size() != b.params.size() || writtenResult(a) != writtenResult(b)) {
                return false;
            }
            return std::ranges::equal(a.params, b.params, [&](const auto& x, const auto& y) {
                return parameterKey(a, x) == parameterKey(b, y);
            });
        };
        for (std::size_t later = 1; later < def.clauses.size(); ++later) {
            const auto& clause = def.clauses[later];
            const auto shadowing = std::find_if(
                def.clauses.begin(), def.clauses.begin() + static_cast<std::ptrdiff_t>(later),
                [&](const ast::FunctionClause& earlier) {
                    return !earlier.refusedGuard &&
                           std::ranges::all_of(earlier.params, takesAnything) &&
                           sameParameters(earlier, clause);
                });
            if (shadowing != def.clauses.begin() + static_cast<std::ptrdiff_t>(later)) {
                diagnostics.push_back(makeDiagnostic(
                    Diagnostic::Level::Error, diag::Code::ClauseNeverRuns, clause.location,
                    {{"name", def.name}, {"line", std::to_string(shadowing->location.line)}}));
            }
        }
    }

    // `make Integer do let +(o: Integer)`: two numbers meet in a built-in
    // operator, which both backends run without looking for one of a `make`
    // (kexhq/kex#1378).
    auto refuseBuiltinOperators(const ast::MakeDef& make) -> void {
        static const std::unordered_set<std::string> numbers{"Integer", "Float", "Number"};
        static const std::unordered_set<std::string> builtIn{"+", "-",  "*",  "/",  "%", "<",
                                                             ">", "<=", ">=", "==", "!="};
        const auto* target = make.target ? std::get_if<ast::TypeName>(&make.target->kind) : nullptr;
        if (!target || target->parts.size() != 1 || !numbers.contains(target->parts.front())) {
            return;
        }
        for (const auto& item : make.body) {
            const auto* function = std::get_if<std::unique_ptr<ast::FunctionDef>>(&item);
            if (!function || !*function || !builtIn.contains((*function)->name)) {
                continue;
            }
            for (const auto& clause : (*function)->clauses) {
                if (clause.params.size() != 1 || !clause.params.front().type ||
                    !*clause.params.front().type) {
                    continue;
                }
                const auto* operand =
                    std::get_if<ast::TypeName>(&(*clause.params.front().type)->kind);
                if (operand && operand->parts.size() == 1 &&
                    numbers.contains(operand->parts.front())) {
                    diagnostics.push_back(makeDiagnostic(
                        Diagnostic::Level::Error, diag::Code::BuiltinOperatorNeverRuns,
                        clause.location,
                        {{"name", (*function)->name},
                         {"type", target->parts.front()},
                         {"operand", operand->parts.front()}}));
                }
            }
        }
    }

    // Outside a `make`, `trait` or `serving` block there is no receiver to
    // leave out (`:>`) or to name the type of (`This`). The checker refuses
    // `@` and `this` there, where it binds patterns and types expressions.
    auto refuseReceiver(const ast::TypeAnnotation& annotation) -> void {
        if (annotation.implicitThis) {
            diagnostics.push_back(makeDiagnostic(
                Diagnostic::Level::Error, diag::Code::ImplicitThisSignatureOutsideMake,
                annotation.location));
            return;
        }
        refuseThis(annotation.type, annotation.name);
    }

    auto refuseReceiver(const ast::FunctionDef& def) -> void {
        for (const auto& clause : def.clauses) {
            for (const auto& param : clause.params) {
                if (param.type) {
                    refuseThis(*param.type, def.name);
                }
            }
            if (clause.returnAnnotation) {
                refuseThis(*clause.returnAnnotation, def.name);
            }
        }
    }

    template <typename Items>
    auto walk(const Items& items, bool hasReceiver = false) -> void {
        for (const auto& item : items) {
            std::visit(
                [&](const auto& node) {
                    using T = std::decay_t<decltype(node)>;
                    if (!node) {
                        return;
                    }
                    if constexpr (std::is_same_v<T, std::unique_ptr<ast::FunctionDef>>) {
                        function(*node);
                        moduleInfo(*node, hasReceiver);
                        refuseMissingAt(*node);
                        refuseShadowedClauses(*node);
                        if (!hasReceiver) {
                            refuseReceiver(*node);
                        }
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::TypeAnnotation>>) {
                        if (!hasReceiver) {
                            refuseReceiver(*node);
                        }
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::TraitDef>>) {
                        walk(node->body, true);
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::MakeDef>>) {
                        refuseBuiltinOperators(*node);
                        walk(node->body, true);
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::ModuleDef>>) {
                        walk(node->body);
                    } else if constexpr (
                        std::is_same_v<T, std::unique_ptr<ast::VisibilityBlock>> ||
                        std::is_same_v<T, std::unique_ptr<ast::CompiledBlock>>) {
                        walk(node->items, hasReceiver);
                    }
                },
                item);
        }
    }
};

} // namespace

auto validateDeclarations(
    const ast::Program& program, const TraitRegistry& traits, std::vector<Diagnostic>& diagnostics)
    -> void {
    DeclarationValidator(traits, diagnostics).validate(program);
}

} // namespace kex::semantic
