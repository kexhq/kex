#include "name_index.hxx"

#include "../ast/walk.hxx"
#include "collect_pass.hxx"
#include "module_rules.hxx"
#include "resolve_core.hxx"
#include "typechecker.hxx"

#include <algorithm>
#include <map>
#include <optional>
#include <string_view>
#include <tuple>
#include <unordered_map>

namespace kex::semantic {

namespace {

// The name an expression the checker recorded as a use spells.
auto usedName(const ast::Expr& expr) -> const std::string* {
    if (const auto* identifier = std::get_if<ast::Identifier>(&expr.kind)) {
        return &identifier->name;
    }
    if (const auto* upper = std::get_if<ast::UpperIdentifier>(&expr.kind)) {
        return &upper->name;
    }
    if (const auto* call = std::get_if<ast::FunctionCall>(&expr.kind)) {
        return &call->name;
    }
    if (const auto* tagged = std::get_if<ast::TaggedLiteral>(&expr.kind)) {
        return &tagged->tag;
    }
    if (const auto* capture = std::get_if<ast::CurryExpr>(&expr.kind)) {
        return &capture->name;
    }
    return nullptr;
}

// Where that name is written: past the `~` of a capture.
auto nameLocationOf(const ast::Expr& expr) -> SourceLocation {
    auto location = expr.location;
    if (const auto* capture = std::get_if<ast::CurryExpr>(&expr.kind)) {
        if (capture->nameLocation) {
            return *capture->nameLocation;
        }
        location.column +=
            1 + static_cast<int>(capture->module.empty() ? 0 : capture->module.size() + 1);
    }
    return location;
}

// `Units.SI` of `Units.SI.kilo`.
auto owningModule(const std::string& qualified) -> std::string {
    const auto dot = qualified.rfind('.');
    return dot == std::string::npos ? std::string{} : qualified.substr(0, dot);
}

auto before(const SourceLocation& left, const SourceLocation& right) -> bool {
    return std::tie(left.file, left.line, left.column) <
           std::tie(right.file, right.line, right.column);
}

} // namespace

auto indexNames(
    const ast::Program& program,
    const std::string& path,
    const TypeChecker& checker,
    const ImportedInterfaces* imports,
    ProgramModules& modules,
    bool fileLocalTopLevel) -> std::vector<ScopeSnapshot> {
    const auto eachImported = [&](const std::string& within, const std::string& written,
                                  const std::optional<std::string>& alias,
                                  const std::vector<std::string>& only,
                                  const std::vector<std::string>& except, const auto& visit) {
        forEachImportedName(modules, imports, within, written, alias, only, except, visit);
    };

    // The names each context's `using`s bring in, and where each is from.
    struct Imported {
        std::vector<std::string> names;
        std::vector<resolve_core::ImportScope> origins{1};
        // Names that are only a type there: an expression means a value of the
        // name first (`Location(8, 1)` beside another module's type).
        std::vector<resolve_core::ImportScope> types{1};
    };
    const auto& contexts = checker.scopeContexts();
    std::vector<std::optional<Imported>> importedByContext(contexts.size());
    const auto importedIn = [&](std::size_t id) -> const Imported& {
        auto& imported = importedByContext[id];
        if (imported) {
            return *imported;
        }
        imported.emplace();
        for (const auto& import : contexts[id].imports) {
            if (import.alias) {
                imported->names.push_back(*import.alias);
            }
            eachImported(
                contexts[id].module, import.module, import.alias, import.onlyNames,
                import.exceptNames,
                [&](const std::string& name, const std::string& module,
                    const ImportedNameKind& kind) {
                    imported->names.push_back(name);
                    resolve_core::mergeImportOrigin(
                        kind.isValue ? imported->origins : imported->types, name,
                        {module, !import.onlyNames.empty(), kind.isMakeFunction});
                });
        }
        return *imported;
    };

    std::vector<std::pair<SourceLocation, SymbolInfo*>> references;
    std::vector<std::tuple<SourceLocation, SymbolInfo*, uint32_t>> constructorReferences;
    for (const auto& [expr, context] : checker.nameUses()) {
        const auto* name = usedName(*expr);
        if (!name) {
            continue;
        }
        // The declaration the checker bound it to, where it recorded one.
        std::string module;
        bool isTopLevel = false;
        if (const auto called = checker.calledFunctions().find(expr);
            called != checker.calledFunctions().end()) {
            module = owningModule(called->second);
            isTopLevel = module.empty();
        } else if (const auto constant = checker.referencedConstants().find(expr);
                   constant != checker.referencedConstants().end()) {
            module = owningModule(constant->second);
        }
        auto* symbol = module.empty() ? nullptr : modules.referenced(module, *name, path);
        if (!symbol) {
            const auto& imported = importedIn(context);
            const auto& origins = imported.origins.front().contains(*name)
                                      ? imported.origins.front()
                                      : imported.types.front();
            if (const auto origin = origins.find(*name); !isTopLevel && origin != origins.end()) {
                // A name of a module known only by its interface has no
                // declaration here.
                symbol = modules.referenced(origin->second.module, *name, path);
            } else if ((symbol = modules.referenced({}, *name, path))) {
                // Declared at file level or in a module around the use, and
                // in a workspace, at file level of this file only.
                const auto& within = contexts[context].module;
                const bool encloses = symbol->module.empty() || symbol->module == within ||
                                      within.starts_with(symbol->module + ".");
                if (!encloses || (fileLocalTopLevel && symbol->module.empty() &&
                                  symbol->definition.file != path)) {
                    symbol = nullptr;
                }
            }
        }
        if (symbol) {
            references.emplace_back(nameLocationOf(*expr), symbol);
        }
    }
    // A constant that is a receiver (`SIDES.map`), which reads like a module
    // until the checker decides it.
    for (const auto& [expr, constant] : checker.referencedConstants()) {
        const auto* name = usedName(*expr);
        if (auto* symbol =
                name ? modules.referenced(owningModule(constant), *name, path) : nullptr) {
            references.emplace_back(nameLocationOf(*expr), symbol);
        }
    }
    // The types each make function is for, by where its name is written.
    std::map<std::tuple<std::string_view, int, int>, const std::vector<std::string>*> madeFor;
    const auto placeOf = [](const SourceLocation& location) {
        return std::tuple{location.file, location.line, location.column};
    };
    ast::forEachDeclared<ast::MakeDef>(program, [&](const ast::MakeDef& make) {
        const auto targets = checker.makeTargetIdentities().find(&make);
        if (targets == checker.makeTargetIdentities().end()) {
            return;
        }
        const auto note = [&](const auto& item) {
            if (const auto* function = std::get_if<std::unique_ptr<ast::FunctionDef>>(&item);
                function && *function) {
                const auto& def = **function;
                madeFor[placeOf(def.nameLocation.line > 0 ? def.nameLocation : def.location)] =
                    &targets->second;
            }
        };
        for (const auto& item : make.body) {
            note(item);
            if (const auto* block = std::get_if<std::unique_ptr<ast::VisibilityBlock>>(&item);
                block && *block) {
                for (const auto& inner : (*block)->items) {
                    note(inner);
                }
            }
        }
    });
    // A method call is a reference to the function the checker decided it
    // runs: the receiver type's own `make` function, or its home module's.
    for (const auto& [expr, decided] : checker.decidedCalls()) {
        // `~entry` where a function is expected.
        if (const auto* capture = std::get_if<ast::CurryExpr>(&expr->kind);
            capture && decided.kind == CallKind::FunctionReference) {
            if (auto* symbol =
                    modules.referenced(owningModule(decided.owner), capture->name, path)) {
                references.emplace_back(nameLocationOf(*expr), symbol);
            }
            continue;
        }
        const auto* call = std::get_if<ast::MethodCall>(&expr->kind);
        if (!call || call->methodLocation.line == 0) {
            continue;
        }
        SymbolInfo* symbol = nullptr;
        if (decided.kind == CallKind::ModuleFunction) {
            symbol = modules.referenced(owningModule(decided.owner), call->method, path);
        } else if (decided.kind == CallKind::OwnMethod) {
            // Of two modules' functions of one name for the type, the one the
            // checker selected (kexhq/kex#1457).
            const auto selected = checker.selectedCallSignatures().find(expr);
            // The type as the checker names it (`Geo.Circle`); a `make`
            // target as written (`Circle` inside `module Geo`).
            for (auto& candidate : modules.symbols()) {
                if (candidate.kind != SymbolKind::Function || candidate.name != call->method ||
                    candidate.makeTarget.empty()) {
                    continue;
                }
                const auto written =
                    candidate.module.empty() || candidate.makeTarget.find('.') != std::string::npos
                        ? candidate.makeTarget
                        : candidate.module + "." + candidate.makeTarget;
                const auto targets = madeFor.find(placeOf(candidate.definition));
                const bool isMadeFor =
                    targets != madeFor.end()
                        ? std::ranges::find(*targets->second, decided.owner) !=
                              targets->second->end()
                        : written == decided.owner || candidate.makeTarget == decided.owner;
                if (isMadeFor) {
                    const bool isSelected = selected == checker.selectedCallSignatures().end() ||
                                            candidate.module == selected->second.makeModule;
                    symbol = symbol && !isSelected ? symbol : &candidate;
                    if (isSelected) {
                        break;
                    }
                }
            }
        }
        if (symbol) {
            references.emplace_back(call->methodLocation, symbol);
        }
    }
    // A qualified call (`Geo.area(2)`) is a reference to the function of the
    // module its receiver names, as the checker resolved that receiver. The
    // language server found these by spelling instead: the qualifier before
    // every token of the name in the open documents.
    for (const auto& [expr, signature] : checker.selectedCallSignatures()) {
        (void)signature;
        const auto* call = std::get_if<ast::MethodCall>(&expr->kind);
        if (!call || !call->receiver || call->methodLocation.line == 0) {
            continue;
        }
        const auto receiver = checker.decidedCalls().find(call->receiver.get());
        if (receiver == checker.decidedCalls().end() ||
            receiver->second.kind != CallKind::ModuleReference) {
            continue;
        }
        if (auto* symbol = modules.referenced(receiver->second.owner, call->method, path)) {
            references.emplace_back(call->methodLocation, symbol);
        }
    }
    // A type named in an annotation, or a record constructed, is a reference
    // to the type the checker resolved the name to.
    const auto recordNamed = [&](const std::string& identity) {
        const auto module = owningModule(identity);
        return modules.referenced(
            module, module.empty() ? identity : identity.substr(module.size() + 1), path);
    };
    // Where the type's own name is written: `Name` of `Web.Name`.
    const auto nameWrittenAt = [](const ast::TypeExpr& type) {
        auto location = type.location;
        const auto* generic = std::get_if<ast::GenericType>(&type.kind);
        const auto* name = generic ? &generic->name : std::get_if<ast::TypeName>(&type.kind);
        for (size_t i = 0; name && i + 1 < name->parts.size(); ++i) {
            location.column += static_cast<int>(name->parts[i].size()) + 1;
        }
        return location;
    };
    for (const auto& [type, identity] : checker.annotatedAliases()) {
        if (auto* symbol = recordNamed(identity)) {
            references.emplace_back(nameWrittenAt(*type), symbol);
        }
    }
    for (const auto& [type, identity] : checker.annotatedTypes()) {
        // An alias is itself, not the type it stands for.
        if (checker.annotatedAliases().contains(type)) {
            continue;
        }
        if (auto* symbol = recordNamed(identity)) {
            references.emplace_back(nameWrittenAt(*type), symbol);
        }
    }
    // A record named in a pattern (`Point { x }`), and a constructor
    // (`Tint(3)`, `Shades.Light`), which leads to the type declaring it.
    const auto visitPattern = [&](const ast::Pattern& whole) {
        ast::forEachSubPattern(whole, [&](const ast::Pattern& pattern) {
            if (const auto* record = std::get_if<ast::RecordPattern>(&pattern.kind)) {
                if (const auto found = checker.recordPatterns().find(record);
                    found != checker.recordPatterns().end()) {
                    if (auto* symbol = recordNamed(found->second)) {
                        references.emplace_back(pattern.location, symbol);
                    }
                }
            } else if (const auto* made = std::get_if<ast::ConstructorPattern>(&pattern.kind)) {
                const auto found = checker.patternConstructors().find(&pattern);
                auto* symbol = found == checker.patternConstructors().end()
                                   ? nullptr
                                   : recordNamed(found->second);
                if (symbol && symbol->kind == SymbolKind::Type) {
                    auto location = pattern.location;
                    if (!made->module.empty()) {
                        location.column += static_cast<int>(made->module.size()) + 1;
                    }
                    constructorReferences.emplace_back(
                        location, symbol, static_cast<uint32_t>(made->name.size()));
                }
            }
        });
    };
    const auto visitExpr = [&](const auto& self, const ast::Expr& expr) -> void {
        ast::forEachOwnedPattern(expr, visitPattern);
        if (const auto decided = checker.decidedCalls().find(&expr);
            decided != checker.decidedCalls().end() &&
            decided->second.kind == CallKind::Constructor &&
            (std::holds_alternative<ast::FunctionCall>(expr.kind) ||
             std::holds_alternative<ast::UpperIdentifier>(expr.kind))) {
            if (auto* symbol = recordNamed(decided->second.owner);
                symbol && symbol->kind == SymbolKind::Type) {
                const auto* call = std::get_if<ast::FunctionCall>(&expr.kind);
                const auto& written =
                    call ? call->name : std::get<ast::UpperIdentifier>(expr.kind).name;
                constructorReferences.emplace_back(
                    expr.location, symbol, static_cast<uint32_t>(written.size()));
            }
        }
        ast::forEachChild(expr, [&](const ast::ExprPtr& child) {
            if (child) {
                self(self, *child);
            }
        });
    };
    ast::forEachBodyExpr(program, [&](const ast::Expr& body) { visitExpr(visitExpr, body); });
    ast::forEachFunction(program, [&](const ast::FunctionDef& function) {
        for (const auto& clause : function.clauses) {
            for (const auto& param : clause.params) {
                if (param.pattern && *param.pattern) {
                    visitPattern(**param.pattern);
                }
            }
        }
    });
    for (const auto& [expr, type] : checker.typeMap()) {
        const auto* construction = std::get_if<ast::RecordConstruction>(&expr->kind);
        const auto* named = construction && type ? std::get_if<NamedType>(&type->kind) : nullptr;
        // Only where the record's name is written: not `New { ... }`.
        if (!named || !(named->name == construction->typeName ||
                        named->name.ends_with("." + construction->typeName))) {
            continue;
        }
        if (auto* symbol = recordNamed(named->name)) {
            references.emplace_back(expr->location, symbol);
        }
    }
    // A `using` is a reference to each name it brings in.
    forEachUsing(program, [&](const WrittenUsing& written) {
        eachImported(
            written.within, written.module.dotted(), written.alias, written.onlyNames,
            written.exceptNames,
            [&](const std::string& name, const std::string& module, const ImportedNameKind&) {
                if (auto* symbol = modules.referenced(module, name, path)) {
                    references.emplace_back(written.location, symbol);
                }
            });
    });
    std::stable_sort(references.begin(), references.end(), [](const auto& left, const auto& right) {
        return before(left.first, right.first);
    });
    // One place found by two of the answers above is one reference.
    references.erase(
        std::unique(
            references.begin(), references.end(),
            [](const auto& left, const auto& right) {
                return left.second == right.second && !before(left.first, right.first) &&
                       !before(right.first, left.first);
            }),
        references.end());
    for (const auto& [location, symbol] : references) {
        symbol->references.push_back(location);
        symbol->referenceLengths.push_back(0);
    }
    for (const auto& [location, symbol, length] : constructorReferences) {
        symbol->references.push_back(location);
        symbol->referenceLengths.push_back(length);
    }

    std::vector<ScopeSnapshot> scopes;
    for (const auto& [expr, bound] : checker.scopeNames()) {
        if (!path.empty() && expr->location.file != path) {
            continue;
        }
        auto names = bound.bound;
        const auto& imported = importedIn(bound.context).names;
        names.insert(names.end(), imported.begin(), imported.end());
        std::sort(names.begin(), names.end());
        names.erase(std::unique(names.begin(), names.end()), names.end());
        scopes.push_back({expr->location, std::move(names)});
    }
    // In source order; of two at one place the one that sees more last.
    std::sort(scopes.begin(), scopes.end(), [](const auto& left, const auto& right) {
        if (before(left.location, right.location)) {
            return true;
        }
        if (before(right.location, left.location)) {
            return false;
        }
        if (left.names.size() != right.names.size()) {
            return left.names.size() < right.names.size();
        }
        return left.names < right.names;
    });
    return scopes;
}

auto buildNameIndex(
    const ast::Program& program,
    const std::string& path,
    const TypeChecker& checker,
    const ImportedInterfaces* imports) -> NameIndex {
    ProgramModules modules(collectSymbols(program, path));
    NameIndex index;
    index.completionScopes = indexNames(program, path, checker, imports, modules);
    index.symbols = std::move(modules.symbols());
    return index;
}

} // namespace kex::semantic
