#include "ast/pattern_names.hxx"
#include "../ast/function_groups.hxx"
#include "../common/signature_params.hxx"
#include "../ast/type_text.hxx"
#include "../common/name_case.hxx"
#include "../ast/clone.hxx"
#include "../ast/walk.hxx"
#include "../common/mangle.hxx"
#include "typechecker.hxx"
#include "../common/stack_guard.hxx"
#include "analyzer.hxx"
#include "collect_pass.hxx"
#include "declaration_validator.hxx"
#include "module_rules.hxx"
#include "../common/type_def_utils.hxx"
#include "../common/runtime_dir.hxx"
#include "../common/well_known.hxx"
#include "typechecker_internal.hxx"
#include "exhaustiveness.hxx"
#include "resolve_core.hxx"
#include <cctype>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <set>
#include <unordered_set>
#include <utility>

namespace kex::semantic {

using namespace kex::semantic::detail;

namespace {

// The types a `make` target covers, one per member of a union target (`make
// Float | Integer`): each as written (`String`, `List`, `Optional`, `Number`),
// a declared type by its identity instead (`Units.SI.SIPrefix`). A transparent
// alias is the type it stands for, named as that type written directly would
// be: `make Name` (`type Name = String`) is `String`, an alias of a list or a
// map is `List` or `Map`, and one of a tuple has no name, as `make (A, B)`.
// `typeValueOwner` names the owner of a `make Type<Point>` (empty when the
// target is no type value of one type).
auto makeOwnerNames(
    const ast::TypeExprPtr& written,
    const TypePtr& target,
    const std::function<std::string(const TypePtr&)>& typeValueOwner) -> std::vector<std::string> {
    auto names = kex::makeTargetNames(written);
    std::vector<TypePtr> members;
    const auto flatten = [&](const auto& self, const TypePtr& type) -> void {
        if (const auto* un = type ? std::get_if<UnionType>(&type->kind) : nullptr) {
            for (const auto& member : un->members) {
                self(self, member);
            }
        } else {
            members.push_back(type);
        }
    };
    flatten(flatten, target);
    if (members.size() == names.size()) {
        for (std::size_t i = 0; i < names.size(); ++i) {
            if (!members[i]) {
                continue;
            }
            if (const auto* named = std::get_if<NamedType>(&members[i]->kind)) {
                const auto owner = typeValueOwner(members[i]);
                names[i] = owner.empty() ? named->name : owner;
            } else if (std::holds_alternative<PrimitiveType>(members[i]->kind)) {
                names[i] = typeToString(members[i]);
            } else if (std::holds_alternative<ListType>(members[i]->kind)) {
                names[i] = kex::names::kListType;
            } else if (std::holds_alternative<MapType>(members[i]->kind)) {
                names[i] = kex::names::kMapType;
            } else if (std::holds_alternative<TupleType>(members[i]->kind)) {
                names[i].clear();
            }
        }
    }
    return names;
}

} // namespace

auto TypeChecker::check(
    const ast::Program& program,
    std::vector<Diagnostic>& diagnostics,
    const std::vector<std::string>& entryFiles) -> void {
    m_diagnostics = &diagnostics;
    m_reportedOutOfStack = false;
    m_entryFiles = entryFiles;
    m_checkedProgram = &program;
    m_reportedIndistinguishable.clear();
    m_writtenTypes.clear();
    m_valueTests.clear();
    m_unannotatedFunctionsReady = false;
    m_unannotatedFunctions.clear();
    m_callResults.clear();
    m_bodiesInProgress.clear();
    m_clauseCoverageGaps.clear();
    m_clauseCoverageSites.clear();
    m_makeTargetIdentities.clear();
    m_typeValueOwners.clear();
    m_unannotatedParamOwner.clear();
    m_parameterDemands.clear();
    m_demandedCalls.clear();
    m_patternCalls.clear();
    m_conversionCalls.clear();
    m_definitionOfClause.clear();
    m_nameUses.clear();
    m_scopeNames.clear();
    m_localDefinitions.clear();
    m_bindingSites.clear();
    m_scopeContexts.clear();
    m_scopeContextIds.clear();
    m_namespaceRoots.clear();
    m_patternBindings.clear();
    m_parameterTypes.clear();
    m_boundPatternTypes.clear();
    m_clauseTypes.clear();
    m_recordKeys.clear();
    m_optionalFields.clear();
    m_typeReferences.clear();
    m_stringPatterns.clear();
    m_formOnlyTypePatterns.clear();
    m_constantPatterns.clear();
    m_patternConstructors.clear();
    m_justArguments.clear();
    m_calledTypeValues.clear();
    m_functionSignatures.clear();
    m_resolvedCalls.clear();
    m_captureCalls.clear();
    m_ownerCaptureCalls.clear();
    m_letterReceiverCalls.clear();
    m_defaultedCalls.clear();
    m_liftedOperators.clear();
    m_pendingCaptureCalls.clear();
    m_pendingOperatorCaptures.clear();
    m_blockFailures.clear();
    m_letterPlaceholders.clear();
    m_pendingLetters.clear();
    m_calledModules.clear();
    m_selectedCallSignatures.clear();
    m_threadedBlocks.clear();
    m_bareCalls.clear();
    m_captureSignatures.clear();
    m_capturesIntoFoul.clear();
    m_traitDefaultClauses.clear();
    m_traitDefaults.clear();
    m_traitDefaultDeclarations.clear();
    m_inheritedPendingResults.clear();
    m_shownThroughDistinct.clear();
    m_referencedModules.clear();
    m_localModules.clear();
    m_moduleConstructors.clear();
    m_declaredTypeArity.clear();
    m_adtVariants.clear();
    m_adtOfConstructor.clear();
    m_nullaryConstructors.clear();
    m_nullaryVariants.clear();
    m_receiverSignatures.clear();
    m_higherKindedRequirements.clear();
    m_traitParameterLetters.clear();
    m_importedTypeBindings.clear();
    m_slotFunctionNames.clear();
    m_makeFunctionNames.clear();
    m_makeFunctionReceivers.clear();
    m_makeFunctionArities.clear();
    m_qualifiedPublished.clear();
    m_overloadPurity.clear();
    m_scopedDeclaredSignatures.clear();
    m_typeAliases.clear();
    m_distinctTypes.clear();
    m_recordFields.clear();
    m_guessedReceiverTypes.clear();
    m_constructorOwners.clear();
    m_declaredConstructors.clear();
    m_requiredRecordFields.clear();
    if (m_importedInterfaces) {
        m_distinctTypes = m_importedInterfaces->distinctTypes;
    }
    if (m_importedInterfaces) {
        m_recordFields = m_importedInterfaces->recordFields;
    }
    m_currentModulePath.clear();
    m_scopeStack.clear();
    m_importScopeStack.clear();
    m_declarationImports.clear();
    m_functionImports.clear();
    m_makeImports.clear();
    m_mainImports.clear();
    m_recordImports.clear();
    m_typeImports.clear();
    m_annotationImports.clear();
    m_traitImports.clear();
    pushScope();

    m_importedModulePaths.clear();
    m_programModules = std::make_shared<ProgramModules>(collectSymbols(program));
    // What a merged dependency's file declares outside its module is that
    // file's own, as it is where the file is compiled apart.
    m_fileLocalTopLevel.clear();
    if (!m_entryFiles.empty()) {
        const auto own = [&](std::string_view file) {
            return std::find(m_entryFiles.begin(), m_entryFiles.end(), file) != m_entryFiles.end();
        };
        std::unordered_set<std::string> entryNames;
        const auto each = [&](const auto& visit) {
            for (const auto& item : program.items) {
                if (const auto* function = std::get_if<std::unique_ptr<ast::FunctionDef>>(&item);
                    function && *function) {
                    visit((*function)->name, (*function)->location.file);
                } else if (const auto* type = std::get_if<std::unique_ptr<ast::TypeDef>>(&item);
                           type && *type) {
                    if (auto constructors = kex::typeConstructors(**type)) {
                        for (const auto& constructor : *constructors) {
                            visit(constructor.name, (*type)->location.file);
                        }
                    }
                }
            }
        };
        each([&](const std::string& name, std::string_view file) {
            if (own(file)) {
                entryNames.insert(name);
            }
        });
        // Not what the standard library declares at its top level: its
        // interfaces hand those names to every program, bare.
        const auto everywhere = [&](const std::string& name) {
            if (!m_importedInterfaces) {
                return false;
            }
            if (m_importedInterfaces->receiverFunctions.count(name)) {
                return true;
            }
            for (const auto& adt : m_importedInterfaces->adts) {
                if (std::find(adt.constructors.begin(), adt.constructors.end(), name) !=
                    adt.constructors.end()) {
                    return true;
                }
            }
            return std::any_of(
                m_importedInterfaces->modules.begin(), m_importedInterfaces->modules.end(),
                [&](const auto& module) {
                    return module.second.automaticImport && module.second.exports.count(name);
                });
        };
        each([&](const std::string& name, std::string_view file) {
            if (!own(file) && !entryNames.contains(name) && !everywhere(name)) {
                m_fileLocalTopLevel.try_emplace(name, std::string(file));
            }
        });
    }
    m_reportedOnce.clear();
    auto selectionFor = [this](const ast::UsingBlock& block) {
        ImportSelection selection;
        selection.module += block.module.dotted();
        selection.onlyNames = block.onlyNames;
        selection.exceptNames = block.exceptNames;
        selection.alias = block.alias;
        selection.location = block.location;
        m_importedModulePaths.insert(selection.module);
        return selection;
    };
    // A `private do ... end` / `visible do ... end` block is a plain
    // container: the declarations inside it see exactly the imports that are
    // active around it. Without this, annotations on those functions resolved
    // record names without the enclosing `using`, so the same record came out
    // qualified in one signature and bare in another.
    auto collectVisibilityImports = [&](const ast::VisibilityBlock& block,
                                        const std::vector<ImportSelection>& active) {
        for (const auto& visible : block.items) {
            if (const auto* fn = std::get_if<std::unique_ptr<ast::FunctionDef>>(&visible);
                fn && *fn) {
                m_functionImports[fn->get()] = active;
            } else if (const auto* make = std::get_if<std::unique_ptr<ast::MakeDef>>(&visible);
                       make && *make) {
                m_makeImports[make->get()] = active;
            } else if (const auto* record = std::get_if<std::unique_ptr<ast::RecordDef>>(&visible);
                       record && *record) {
                m_recordImports[record->get()] = active;
            } else if (const auto* type = std::get_if<std::unique_ptr<ast::TypeDef>>(&visible);
                       type && *type) {
                m_typeImports[type->get()] = active;
            } else if (const auto* annotation =
                           std::get_if<std::unique_ptr<ast::TypeAnnotation>>(&visible);
                       annotation && *annotation) {
                m_annotationImports[annotation->get()] = active;
            }
        }
    };
    std::function<void(const ast::ModuleDef&, std::vector<ImportSelection>, const std::string&)>
        collectModuleImports;
    collectModuleImports = [&](const ast::ModuleDef& module, std::vector<ImportSelection> active,
                               const std::string& parent) {
        const auto path = ast::nestedModulePath(parent, module.name);
        for (const auto& item : module.body) {
            std::visit(
                [&](const auto& node) {
                    using T = std::decay_t<decltype(node)>;
                    if constexpr (std::is_same_v<T, std::unique_ptr<ast::UsingBlock>>) {
                        if (node && node->body.empty()) {
                            active.push_back(selectionFor(*node));
                            reportAmbiguousImports(active, path);
                        }
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::FunctionDef>>) {
                        if (node) {
                            m_functionImports[node.get()] = active;
                        }
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::MakeDef>>) {
                        if (node) {
                            m_makeImports[node.get()] = active;
                        }
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::RecordDef>>) {
                        if (node) {
                            m_recordImports[node.get()] = active;
                        }
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::TypeDef>>) {
                        if (node) {
                            m_typeImports[node.get()] = active;
                        }
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::TypeAnnotation>>) {
                        if (node) {
                            m_annotationImports[node.get()] = active;
                        }
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::TraitDef>>) {
                        if (node) {
                            m_traitImports[node.get()] = active;
                        }
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::VisibilityBlock>>) {
                        if (node) {
                            collectVisibilityImports(*node, active);
                        }
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::ModuleDef>>) {
                        if (node) {
                            collectModuleImports(*node, active, path);
                        }
                    }
                },
                item);
        }
    };
    std::vector<ImportSelection> topLevelImports;
    // The file each top-level `using` was written in. A module merged in from
    // another file is not in that `using`'s scope: the entry file's imports
    // reached every dependency's declarations and resolved THEIR bare names
    // against what the application happened to import (kexhq/kex#476).
    std::vector<std::string_view> topLevelImportFiles;
    auto importsVisibleIn = [&](const ast::ModuleDef& module) {
        std::vector<ImportSelection> visible;
        for (size_t i = 0; i < topLevelImports.size(); ++i) {
            if (topLevelImportFiles[i] == module.location.file) {
                visible.push_back(topLevelImports[i]);
            }
        }
        return visible;
    };
    for (const auto& item : program.items) {
        std::visit(
            [&](const auto& node) {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, std::unique_ptr<ast::UsingBlock>>) {
                    if (node && node->body.empty()) {
                        topLevelImports.push_back(selectionFor(*node));
                        topLevelImportFiles.push_back(node->location.file);
                        // Against the `using`s of its own file.
                        std::vector<ImportSelection> sameFile;
                        for (size_t i = 0; i < topLevelImports.size(); ++i) {
                            if (topLevelImportFiles[i] == node->location.file) {
                                sameFile.push_back(topLevelImports[i]);
                            }
                        }
                        reportAmbiguousImports(sameFile, "");
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::RecordDef>>) {
                    if (node) {
                        m_recordImports[node.get()] = topLevelImports;
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::TypeDef>>) {
                    if (node) {
                        m_typeImports[node.get()] = topLevelImports;
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::TypeAnnotation>>) {
                    if (node) {
                        m_annotationImports[node.get()] = topLevelImports;
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::TraitDef>>) {
                    if (node) {
                        m_traitImports[node.get()] = topLevelImports;
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::FunctionDef>>) {
                    if (node) {
                        m_functionImports[node.get()] = topLevelImports;
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::MakeDef>>) {
                    if (node) {
                        m_makeImports[node.get()] = topLevelImports;
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::MainBlock>>) {
                    if (node) {
                        m_mainImports[node.get()] = topLevelImports;
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::VisibilityBlock>>) {
                    if (node) {
                        collectVisibilityImports(*node, topLevelImports);
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::ModuleDef>>) {
                    if (node) {
                        collectModuleImports(*node, importsVisibleIn(*node), "");
                    }
                }
            },
            item);
    }

    std::function<void(const ast::ModuleDef&)> collectLocalModule = [&](const ast::ModuleDef& mod) {
        m_localModules.insert(mod.name);
        for (const auto& item : mod.body) {
            std::visit(
                [&](const auto& node) {
                    using T = std::decay_t<decltype(node)>;
                    if constexpr (std::is_same_v<T, std::unique_ptr<ast::ModuleDef>>) {
                        if (node) {
                            collectLocalModule(*node);
                        }
                    }
                },
                item);
        }
    };
    for (const auto& item : program.items) {
        std::visit(
            [&](const auto& node) {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, std::unique_ptr<ast::ModuleDef>>) {
                    if (node) {
                        collectLocalModule(*node);
                    }
                }
            },
            item);
    }

    if (m_importedInterfaces) {
        // Constructor names are only unique per ADT: `Kilo` is a nullary
        // Units.Data prefix and a one-payload Units.SI prefix. These maps are
        // keyed by bare constructor name, so a name claimed by two different
        // ADTs is dropped rather than resolved last-writer-wins — which would
        // reject correct patterns against whichever ADT lost.
        std::unordered_set<std::string> ambiguous;
        // What each constructor holds, as declared: `info` in `FunctionDef(info)`
        // is a `Kex.AST.FunctionInfo`.
        const auto importedPayloads = [](const ImportedADT& adt, const std::string& ctor) {
            const auto declared = adt.constructorParamTypes.find(ctor);
            return declared == adt.constructorParamTypes.end() ? std::vector<TypePtr>{}
                                                               : declared->second;
        };
        for (const auto& adt : m_importedInterfaces->adts) {
            m_adtVariants[adt.name] = adt.constructors;
            for (const auto& ctor : adt.constructors) {
                const auto declared = adt.constructorArities.find(ctor);
                if (declared == adt.constructorArities.end() || declared->second == 0) {
                    m_nullaryVariants[adt.name].insert(ctor);
                }
                const auto declaredArity = declared == adt.constructorArities.end()
                                               ? 0
                                               : static_cast<size_t>(declared->second);
                m_constructorOwners[ctor].push_back(
                    {adt.name, declaredArity, adt.typeParamCount > 0, adt.module});
                // A module's constructors are in scope by their bare names
                // only inside it or under a `using`, the way this program's
                // own module ADTs are (registerAdtsInModule): registered per
                // module, never in the bare-name tables below.
                if (!adt.module.empty()) {
                    m_moduleConstructors[adt.module].try_emplace(
                        ctor, ModuleConstructor{adt.name, declaredArity, true, true});
                    if (adt.typeParamCount || adt.constructorTypeParamSlots.contains(ctor)) {
                        ConstructorResult result;
                        result.adtName = adt.name;
                        result.typeParamCount = adt.typeParamCount;
                        if (auto slots = adt.constructorTypeParamSlots.find(ctor);
                            slots != adt.constructorTypeParamSlots.end()) {
                            result.slots = slots->second;
                        }
                        result.payloadTypes = importedPayloads(adt, ctor);
                        result.modulePath = adt.module;
                        m_constructorResult[kex::mangle::qualify(adt.module, ctor)] =
                            std::move(result);
                    }
                    continue;
                }
                auto [owner, fresh] = m_adtOfConstructor.try_emplace(ctor, adt.name);
                if (!fresh && owner->second != adt.name) {
                    ambiguous.insert(ctor);
                    continue;
                }
                auto arity = adt.constructorArities.find(ctor);
                if (arity != adt.constructorArities.end()) {
                    m_constructorArity[ctor] = arity->second;
                    if (arity->second == 0) {
                        m_nullaryConstructors.insert(ctor);
                    }
                }
                if (adt.typeParamCount || adt.constructorTypeParamSlots.contains(ctor)) {
                    ConstructorResult result;
                    result.adtName = adt.name;
                    result.typeParamCount = adt.typeParamCount;
                    if (auto slots = adt.constructorTypeParamSlots.find(ctor);
                        slots != adt.constructorTypeParamSlots.end()) {
                        result.slots = slots->second;
                    }
                    result.payloadTypes = importedPayloads(adt, ctor);
                    m_constructorResult[ctor] = std::move(result);
                }
            }
        }
        for (const auto& ctor : ambiguous) {
            m_adtOfConstructor.erase(ctor);
            m_constructorArity.erase(ctor);
            m_nullaryConstructors.erase(ctor);
            m_constructorResult.erase(ctor);
        }
    }

    // The program's own top-level types that reuse a prelude type's name
    // (`record ParseError`): its values carry NamedType::shadowsPrelude,
    // so the two stay different types under one spelling.
    m_preludeShadows.clear();
    m_shadowingConstructors.clear();
    if (m_importedInterfaces) {
        const auto preludeType = [&](const std::string& name) {
            return m_importedInterfaces->recordFields.contains(name) ||
                   m_importedInterfaces->typeAliases.contains(name) ||
                   m_importedInterfaces->distinctTypes.contains(name) ||
                   std::any_of(
                       m_importedInterfaces->adts.begin(), m_importedInterfaces->adts.end(),
                       [&](const ImportedADT& adt) {
                           return adt.module.empty() && adt.name == name;
                       });
        };
        for (const auto& item : program.items) {
            std::visit(
                [&](const auto& node) {
                    using T = std::decay_t<decltype(node)>;
                    if constexpr (
                        std::is_same_v<T, std::unique_ptr<ast::TypeDef>> ||
                        std::is_same_v<T, std::unique_ptr<ast::RecordDef>>) {
                        // Not the standard library's own: checked as a unit of a
                        // program (`using Date` on BEAM), its `record Date` is the
                        // prelude's, and as a shadow every `Date` in date.kex meant
                        // two types ("declared to return Date but body returns Date").
                        if (node && preludeType(node->name) &&
                            !kex::isStandardLibrarySource(node->location.file)) {
                            m_preludeShadows.insert(node->name);
                            if (const auto fields = m_recordFields.find(node->name);
                                fields != m_recordFields.end()) {
                                m_recordFields[preludeRecordKey(node->name)] = fields->second;
                                m_recordFieldOrder[preludeRecordKey(node->name)] =
                                    m_recordFieldOrder[node->name];
                            }
                        }
                    }
                },
                item);
        }
    }

    // The type names the program declares, before anything resolves an
    // annotation (ADT payloads below already do).
    registerDeclaredAliases(program);

    for (const auto& item : program.items) {
        std::visit(
            [&](const auto& node) {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, std::unique_ptr<ast::TypeDef>>) {
                    registerAdt(*node);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::ModuleDef>>) {
                    registerAdtsInModule(*node);
                }
            },
            item);
    }

    for (const auto& item : program.items) {
        if (const auto* function = std::get_if<std::unique_ptr<ast::FunctionDef>>(&item);
            function && *function) {
            m_functionDeclarations.emplace((*function)->name, function->get());
        }
    }
    // A module's functions too, private ones included, by their qualified
    // names: `type Handler = Type.of(handlerType)` inside `module Net.HTTP`
    // names `Net.HTTP.handlerType`.
    {
        const auto collect = [&](const auto& self, const auto& items,
                                 const std::string& module) -> void {
            for (const auto& item : items) {
                std::visit(
                    [&](const auto& node) {
                        using T = std::decay_t<decltype(node)>;
                        if (!node) {
                            return;
                        }
                        if constexpr (std::is_same_v<T, std::unique_ptr<ast::FunctionDef>>) {
                            if (!module.empty()) {
                                m_functionDeclarations.emplace(
                                    kex::mangle::qualify(module, node->name), node.get());
                            }
                        } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::ModuleDef>>) {
                            self(self, node->body, ast::nestedModulePath(module, node->name));
                        } else if constexpr (std::is_same_v<
                                                 T, std::unique_ptr<ast::VisibilityBlock>>) {
                            self(self, node->items, module);
                        }
                    },
                    item);
            }
        };
        collect(collect, program.items, {});
    }
    registerRecordFields(program, /*namesOnly=*/true);

    // Register built-in types
    // (done before registerDeclaredSignatures so annotation TypeExprs can resolve these names)
    // Int is a user-facing alias for Integer (arbitrary precision).
    // Fixed-width integers are available as Int32, Int64, etc.
    // `Atom` among them: without it the annotation resolved to an
    // unregistered NamedType("Atom") while an atom literal infers
    // PrimitiveType{Atom} — same printed name, different kind, so they never
    // matched ("expects Atom | Integer, but got Atom").
    // No "Float" entry — it's not a concrete Type, only a trait name
    // (TraitRegistry, phase 3), satisfied by Float32 and Float64.
    for (const auto name : builtinTypeNames()) {
        m_globals.set(std::string(name), builtinType(name));
    }

    m_globals.set("ENV", Type::map(Type::string(), Type::string()));

    // Imported aliases first; a locally declared name of the same spelling
    // then overwrites it, which is the precedence the rest of the checker uses.
    // Each is held by its identity, and a module's is listed under the module
    // that declares it: a name written bare or qualified reaches it through
    // that module (reachImportedAlias), never by its spelling alone.
    m_moduleAliasMembers.clear();
    m_programAliases.clear();
    m_moduleFiles.clear();
    m_automaticAliasModules.clear();
    if (m_importedInterfaces) {
        for (const auto& [identity, alias] : m_importedInterfaces->typeAliases) {
            m_typeAliases.insert_or_assign(identity, alias.body);
            if (!alias.module.empty()) {
                m_moduleAliasMembers[alias.module].emplace(alias.name, identity);
            }
        }
        // A module every program has (the prelude's) is reached bare, as its
        // types are (shortNameReaches); so is one no interface describes.
        for (const auto& [module, _] : m_moduleAliasMembers) {
            const auto owner = m_importedInterfaces->modules.find(module);
            if (owner == m_importedInterfaces->modules.end() || owner->second.automaticImport) {
                m_automaticAliasModules.push_back(module);
            }
        }
        std::sort(m_automaticAliasModules.begin(), m_automaticAliasModules.end());
    }

    // A slot of a `serving` block compiled on its own is called on its
    // server as one declared here is: `within:` is the call's, not an
    // argument. Only a slot (`remoteSlot`): a module's own `make Server<X>`
    // functions (`client.get` of Net.HTTP, the prelude's `link`) are no slots.
    if (m_importedInterfaces) {
        for (const auto& [name, functions] : m_importedInterfaces->receiverFunctions) {
            for (const auto& function : functions) {
                if (function.remoteSlot && function.visibleByReceiver &&
                    !function.signature.params.empty()) {
                    if (const auto* server =
                            std::get_if<NamedType>(&function.signature.params.front()->kind);
                        server && server->name == kex::names::kServerType &&
                        server->typeArgs.size() == 1) {
                        m_slotFunctionNames.insert(name);
                    }
                }
            }
        }
    }

    // Alias bodies must see the canonical built-in types. Resolving an open
    // row alias before this point made its `String` field a nominal name while
    // record declarations later used the real String type; both printed the
    // same but failed invariant row-field comparison.
    registerTypeAliases(program);
    reportAliasCycles(program);

    // The imported field types seeded above were spelled against the defining
    // module's aliases and never went through resolveTypeExpr; expand them now
    // that the alias table is complete, so an imported record compares the same
    // way a locally declared one does.
    for (auto& [_, fields] : m_recordFields) {
        for (auto& [__, fieldType] : fields) {
            fieldType = expandTypeAliases(fieldType);
        }
    }
    settleConstructorPayloads();

    if (m_importedInterfaces) {
        for (const auto& trait : m_importedInterfaces->traits) {
            m_traits.define(trait);
            // A trait over a constructor (`Functor<F<_>>`) another unit declared:
            // its requirements are functions on any `F<…>`, as a local one's are
            // (registerTraits).
            for (const auto& required : trait.requiredFunctions) {
                if (!required.params.empty() && required.params[0] &&
                    std::holds_alternative<TypeApp>(required.params[0]->kind)) {
                    m_higherKindedRequirements[required.name].push_back(required);
                }
            }
        }
    }
    registerTraits(program);
    registerCapabilityTraits(program);
    linkRequiredTraits(program);
    registerLocalConformances(program);
    collectTypeBounds(program);
    if (m_importedInterfaces) {
        for (const auto& c : m_importedInterfaces->traitConformances) {
            const auto trait = resolveTraitReference(c.traitName, "", nullptr);
            // A type lambda (`make Tagged<_, E>`) another unit declared.
            if (!c.holes.empty()) {
                m_importedConstructorHoles[c.typeName] = c.holes;
            }
            if (c.bounds.empty()) {
                m_traits.registerImplementation(c.typeName, trait);
            } else {
                m_traits.registerConditionalImplementation(c.typeName, trait, c.bounds);
            }
        }
    }
    registerRecordFields(program);
    // Each in its own module: resolved at the top level, `Type.of(handlerType)`
    // named no function, and Net.HTTP's `Handler` was Unknown to every
    // program that imported it.
    for (const auto& alias : m_computedAliases) {
        const auto outer = std::exchange(m_currentModulePath, alias.module);
        m_typeAliases[alias.identity] = resolveTypeQuery(*alias.query);
        m_currentModulePath = outer;
    }
    m_computedAliases.clear();
    validateDeclarations(program, m_traits, diagnostics);
    reportPendingUnknownTypes();
    m_topLevelValueNames.clear();
    for (const auto& item : program.items) {
        if (const auto* main = std::get_if<std::unique_ptr<ast::MainBlock>>(&item);
            main && *main && (*main)->synthetic) {
            for (const auto& e : (*main)->body) {
                if (const auto* let = e ? std::get_if<ast::LetExpr>(&e->kind) : nullptr;
                    let && let->pattern) {
                    ast::forEachSubPattern(*let->pattern, [&](const ast::Pattern& bound) {
                        if (const auto* var = std::get_if<ast::VarPattern>(&bound.kind)) {
                            m_topLevelValueNames.insert(var->name);
                        } else if (const auto* typed = std::get_if<ast::TypePattern>(&bound.kind)) {
                            m_topLevelValueNames.insert(typed->name);
                        } else if (
                            const auto* record = std::get_if<ast::RecordPattern>(&bound.kind)) {
                            for (const auto& field : record->fields) {
                                if (!field.pattern) {
                                    m_topLevelValueNames.insert(field.name);
                                }
                            }
                        }
                    });
                }
            }
        }
    }
    registerDeclaredSignatures(program);
    registerMakeSignatures(program);
    m_moduleReexports.clear();
    registerExports(program);
    preRegisterFunctionSigs(program);

    // Topological ordering: check functions whose callees are all known
    // before checking their callers, so forward-reference calls use real
    // (post-body-check) result types rather than provisional TypeVars.
    // SCCs (mutual recursion) are detected via back-edges in the DFS and
    // kept in their original relative order — pre-registration handles them.
    {
        // Collect names of all user-defined top-level functions.
        std::unordered_set<std::string> userFns;
        for (const auto& item : program.items) {
            std::visit(
                [&](const auto& n) {
                    using T = std::decay_t<decltype(n)>;
                    if constexpr (std::is_same_v<T, std::unique_ptr<ast::FunctionDef>>) {
                        if (n) {
                            userFns.insert(n->name);
                        }
                    }
                },
                item);
        }

        // A top-level value binding (`let frame = Template.html(...)`, a
        // synthetic main holding just that `let`) is a declaration too: a
        // function reading it needs its type, so it takes part in this order
        // under a key no function name can have.
        const auto valueKey = [](const std::string& name) { return "=" + name; };
        std::unordered_map<std::string, size_t> topLevelValues;
        for (size_t i = 0; i < program.items.size(); i++) {
            if (const auto* main = std::get_if<std::unique_ptr<ast::MainBlock>>(&program.items[i]);
                main && *main && (*main)->synthetic && (*main)->body.size() == 1 &&
                (*main)->body.front()) {
                // Every name the pattern binds, not just a lone `let name`: a
                // function reading `scale` from `let (scale, _) = ...` needs
                // its type as much (kexhq/kex#692's fuzz).
                if (const auto* let = std::get_if<ast::LetExpr>(&(*main)->body.front()->kind);
                    let && let->pattern) {
                    ast::forEachSubPattern(*let->pattern, [&](const ast::Pattern& bound) {
                        if (const auto* var = std::get_if<ast::VarPattern>(&bound.kind)) {
                            topLevelValues.try_emplace(var->name, i);
                        } else if (const auto* typed = std::get_if<ast::TypePattern>(&bound.kind)) {
                            topLevelValues.try_emplace(typed->name, i);
                        } else if (
                            const auto* record = std::get_if<ast::RecordPattern>(&bound.kind)) {
                            for (const auto& field : record->fields) {
                                if (!field.pattern) {
                                    topLevelValues.try_emplace(field.name, i);
                                }
                            }
                        }
                    });
                }
            }
        }

        // A top-level `make` or trait providing a function, under a key no
        // function name can have. A function calling one is checked after the
        // block that defines it, so the call meets the parameter types its
        // body inferred: checked first, `w.pick { |c| c }` met `pick(pred) =
        // pred()` with `pred` still open and passed (kexhq/kex#929's fuzz).
        const auto itemKey = [](size_t index) { return "#" + std::to_string(index); };
        std::unordered_map<std::string, std::vector<size_t>> providers;
        std::map<size_t, std::vector<const ast::FunctionDef*>> provided;
        const auto provide = [&](const ast::FunctionDef* fn, size_t index) {
            if (fn) {
                provided[index].push_back(fn);
                auto& indices = providers[fn->name];
                if (indices.empty() || indices.back() != index) {
                    indices.push_back(index);
                }
            }
        };
        for (size_t i = 0; i < program.items.size(); i++) {
            if (const auto* make = std::get_if<std::unique_ptr<ast::MakeDef>>(&program.items[i]);
                make && *make) {
                for (const auto& member : (*make)->body) {
                    if (const auto* fn = std::get_if<std::unique_ptr<ast::FunctionDef>>(&member)) {
                        provide(fn->get(), i);
                    } else if (const auto* block =
                                   std::get_if<std::unique_ptr<ast::VisibilityBlock>>(&member);
                               block && *block) {
                        for (const auto& inner : (*block)->items) {
                            if (const auto* fn =
                                    std::get_if<std::unique_ptr<ast::FunctionDef>>(&inner)) {
                                provide(fn->get(), i);
                            }
                        }
                    }
                }
            } else if (const auto* trait =
                           std::get_if<std::unique_ptr<ast::TraitDef>>(&program.items[i]);
                       trait && *trait) {
                for (const auto& member : (*trait)->body) {
                    if (const auto* fn = std::get_if<std::unique_ptr<ast::FunctionDef>>(&member)) {
                        provide(fn->get(), i);
                    }
                }
            }
        }
        const auto dependOnProviders = [&](const std::string& name, std::set<std::string>& out) {
            if (const auto found = providers.find(name); found != providers.end()) {
                for (const auto index : found->second) {
                    out.insert(itemKey(index));
                }
            }
        };

        // Collect direct call-dependencies for each FunctionDef.
        // Only user-defined function names are tracked; imported package
        // functions are outside this compilation unit and need no ordering.
        std::function<void(const ast::Expr&, std::set<std::string>&)> collectCalls =
            [&](const ast::Expr& e, std::set<std::string>& out) {
                if (const auto* call = std::get_if<ast::FunctionCall>(&e.kind)) {
                    if (userFns.count(call->name)) {
                        out.insert(call->name);
                    }
                    if (topLevelValues.count(call->name)) {
                        out.insert(valueKey(call->name));
                    }
                    dependOnProviders(call->name, out);
                } else if (const auto* tagged = std::get_if<ast::TaggedLiteral>(&e.kind)) {
                    if (userFns.count(tagged->tag)) {
                        out.insert(tagged->tag);
                    }
                } else if (const auto* function = std::get_if<ast::DotCall>(&e.kind)) {
                    if (userFns.count(function->name)) {
                        out.insert(function->name);
                    }
                    dependOnProviders(function->name, out);
                } else if (const auto* id = std::get_if<ast::Identifier>(&e.kind)) {
                    if (topLevelValues.count(id->name)) {
                        out.insert(valueKey(id->name));
                    }
                } else if (const auto* constant = std::get_if<ast::UpperIdentifier>(&e.kind)) {
                    // A constant (`let STEP = 5`) is a function without
                    // parameters, read by its bare name. Checked after a
                    // function above it that read it, it had no type yet
                    // there (kexhq/kex#1448).
                    if (userFns.count(constant->name)) {
                        out.insert(constant->name);
                    }
                }
                ast::forEachChild(e, [&](const ast::ExprPtr& child) { collectCalls(*child, out); });
            };

        std::unordered_map<std::string, std::set<std::string>> deps;
        // Keep a stable list of (name, item-index) for ordering.
        std::vector<std::pair<std::string, size_t>> fnOrder;
        for (size_t i = 0; i < program.items.size(); i++) {
            std::visit(
                [&](const auto& n) {
                    using T = std::decay_t<decltype(n)>;
                    if constexpr (std::is_same_v<T, std::unique_ptr<ast::FunctionDef>>) {
                        if (!n) {
                            return;
                        }
                        std::set<std::string> d;
                        for (const auto& clause : n->clauses) {
                            for (const auto& ex : clause.body) {
                                if (ex) {
                                    collectCalls(*ex, d);
                                }
                            }
                        }
                        d.erase(n->name); // self-recursion: don't depend on self
                        deps[n->name] = std::move(d);
                        fnOrder.emplace_back(n->name, i);
                    }
                },
                program.items[i]);
        }
        for (const auto& [name, index] : topLevelValues) {
            const auto& main = std::get<std::unique_ptr<ast::MainBlock>>(program.items[index]);
            std::set<std::string> d;
            collectCalls(*main->body.front(), d);
            d.erase(valueKey(name));
            deps[valueKey(name)] = std::move(d);
            fnOrder.emplace_back(valueKey(name), index);
        }
        // A providing block is ordered only when a function reaches it, so
        // the rest keep their place after the functions.
        for (const auto& [index, fns] : provided) {
            std::set<std::string> d;
            for (const auto* fn : fns) {
                for (const auto& clause : fn->clauses) {
                    for (const auto& ex : clause.body) {
                        if (ex) {
                            collectCalls(*ex, d);
                        }
                    }
                }
            }
            d.erase(itemKey(index));
            deps[itemKey(index)] = std::move(d);
        }
        // Source order among the nodes, so diagnostics come in the order written.
        std::stable_sort(fnOrder.begin(), fnOrder.end(), [](const auto& left, const auto& right) {
            return left.second < right.second;
        });

        // DFS post-order toposort (handles cycles via visited/onStack sets;
        // back-edge functions are left in original order — pre-registration
        // ensures they still type-check via shared TypeVar unification).
        std::unordered_set<std::string> visited, onStack;
        std::vector<std::string> sorted;
        std::function<void(const std::string&)> dfs = [&](const std::string& name) {
            if (visited.count(name)) {
                return;
            }
            if (onStack.count(name)) {
                return; // back edge: cycle, skip
            }
            onStack.insert(name);
            if (deps.count(name)) {
                for (const auto& dep : deps.at(name)) {
                    dfs(dep);
                }
            }
            onStack.erase(name);
            visited.insert(name);
            sorted.push_back(name);
        };
        for (const auto& [name, _] : fnOrder) {
            dfs(name);
        }

        // Build check order: sorted fn names first (deps before callers),
        // then any non-fn top-level items in their original positions.
        // We do two passes: first check all FunctionDefs in sorted order,
        // then check everything else (types, records, make blocks, main).
        std::unordered_set<std::string> fnChecked;
        std::unordered_set<size_t> valuesChecked;
        for (const auto& name : sorted) {
            if (const auto value = topLevelValues.find(name.substr(1));
                name.starts_with('=') && value != topLevelValues.end()) {
                // Once, however many names its pattern binds.
                if (valuesChecked.insert(value->second).second) {
                    checkTopLevel(program.items[value->second]);
                }
                continue;
            }
            if (name.starts_with('#')) {
                const auto index = std::stoul(name.substr(1));
                if (valuesChecked.insert(index).second) {
                    checkTopLevel(program.items[index]);
                }
                continue;
            }
            // Check ALL FunctionDefs with this name (handles overloaded functions
            // sharing a name — both overloads must be checked and appended to the
            // same overload set). Mark the name done only after the full sweep.
            for (const auto& item : program.items) {
                std::visit(
                    [&](const auto& n) {
                        using T = std::decay_t<decltype(n)>;
                        if constexpr (std::is_same_v<T, std::unique_ptr<ast::FunctionDef>>) {
                            if (n && n->name == name) {
                                checkTopLevel(item);
                            }
                        }
                    },
                    item);
            }
            fnChecked.insert(name);
        }
        // Non-function items and any unchecked functions (e.g. inside modules).
        for (size_t index = 0; index < program.items.size(); index++) {
            if (valuesChecked.count(index)) {
                continue;
            }
            const auto& item = program.items[index];
            std::visit(
                [&](const auto& n) {
                    using T = std::decay_t<decltype(n)>;
                    if constexpr (std::is_same_v<T, std::unique_ptr<ast::FunctionDef>>) {
                        if (n && !fnChecked.count(n->name)) {
                            checkTopLevel(item);
                        }
                    } else {
                        checkTopLevel(item);
                    }
                },
                item);
        }
    }

    popScope();

    // The function captures, now that what they flowed into is resolved.
    // The capture's own type says it best: a generic parameter's (`A -> Bool`)
    // is the signature's variable, the capture's is what it was used as.
    for (const auto& pending : m_pendingCaptureCalls) {
        auto receiver = pending.receiver;
        if (const auto found = m_typeMap.find(pending.value);
            !isFullyConcrete(resolve(receiver)) && found != m_typeMap.end()) {
            const auto type = expandTypeAliases(resolve(found->second));
            if (const auto* function = std::get_if<FuncType>(&type->kind);
                function && function->params.size() == 1) {
                receiver = function->params.front();
            }
        }
        const bool ownFunction =
            isFullyConcrete(resolve(receiver)) &&
            std::ranges::any_of(pending.functions, [&](const Signature& signature) {
                return signature.params.size() == 1 &&
                       argMatchesParam(resolve(receiver), signature.params.front());
            });
        if (!ownFunction) {
            decideCaptureAsCall(*pending.value, *pending.capture, receiver);
        }
    }
    m_pendingCaptureCalls.clear();

    // The operator captures, now that their operands are decided. One still
    // open went where any type does, and is left to what it meets.
    for (const auto& pending : m_pendingOperatorCaptures) {
        const auto type = expandTypeAliases(resolve(pending.expected));
        const auto* function = std::get_if<FuncType>(&type->kind);
        if (!function || function->params.empty()) {
            continue;
        }
        if (const auto operand = resolve(function->params.front()); isFullyConcrete(operand)) {
            inferBinaryOp(pending.op, operand, operand, pending.capture->location);
        }
    }
    m_pendingOperatorCaptures.clear();

    // `m_typeMap` records each expression's type as it was INFERRED, which for
    // anything inferred before its unification is a bare TypeVar; the concrete
    // type only lives in `m_subst`. Consumers outside this class (IR lowering,
    // via Analyzer::typeMap) have no access to the substitution, so they saw
    // `T1` where the checker itself would say `P` — and BEAM lowering silently
    // sent `let p = this; p.advance` to the prelude instead of the receiver's
    // own `make` block. Resolve once, here, so every consumer reads the answer
    // the checker actually reached. Unbound vars resolve to themselves, so a
    // genuinely un-inferred expression is unchanged. Resolved all the way
    // through: a variable bound inside a type (`T7` of `Result<Integer, T7>`)
    // is resolved too, not only one the whole type is.
    for (auto& [expr, type] : m_typeMap) {
        type = resolvedThroughout(type);
    }
    // A type too large to write out (kexhq/kex#1243) is one no consumer can
    // walk: a value doubled forty times over (`let a1 = (a0, a0)`, ...) has
    // 2^40 parts, and hover, lowering and every message read types as trees.
    // Each such expression is left unknown, and the first in the source says
    // why. Measured after every type is resolved, so no node the sizes
    // remember is freed while they are counted.
    {
        std::unordered_map<const Type*, std::size_t> sizes;
        std::vector<std::pair<const ast::Expr*, TypePtr*>> tooLarge;
        for (auto& [expr, type] : m_typeMap) {
            if (writtenTypeSize(type, sizes) >= kInferredTypeLimit) {
                tooLarge.emplace_back(expr, &type);
            }
        }
        const ast::Expr* first = nullptr;
        for (const auto& [expr, type] : tooLarge) {
            if (!first || std::pair(expr->location.line, expr->location.column) <
                              std::pair(first->location.line, first->location.column)) {
                first = expr;
            }
        }
        sizes.clear();
        for (const auto& [expr, type] : tooLarge) {
            *type = Type::unknown();
        }
        if (first && !m_reportedTypeTooLarge) {
            error(
                diag::Code::ExpressionTypeTooLarge, first->location,
                {{"limit", std::to_string(kInferredTypeLimit)}});
        }
    }
    // Same reasoning for pattern bindings: a binding's type is often a fresh
    // variable at the point the pattern is walked, and only a later use says
    // what it is.
    for (auto& binding : m_patternBindings) {
        binding.type = resolvedThroughout(binding.type);
    }
    for (auto& [_, type] : m_parameterTypes) {
        type = resolvedThroughout(type);
    }
    for (auto& [_, type] : m_boundPatternTypes) {
        type = resolvedThroughout(type);
    }
    for (auto& [_, types] : m_clauseTypes) {
        for (auto& param : types.params) {
            param = resolvedThroughout(param);
        }
        if (types.result) {
            types.result = resolvedThroughout(types.result);
        }
    }
    decideOperators(program);

    reportUninferredLetters();
    checkClauseCoverage();
    reportUnknownFunctions();
    reportUnmetDemands();
    reportUnmatchedCalls();
    reportNeverConverting();
    checkUnannotatedCalls(program);
    recordTypeArguments(program);
}

auto TypeChecker::typeHasFunction(const TypePtr& given, const std::string& name) -> bool {
    const auto type = resolve(given);
    if (const auto* named = std::get_if<NamedType>(&type->kind)) {
        if (const auto record = findRecordFields(*named);
            record != m_recordFields.end() && record->second.contains(name)) {
            return true;
        }
        if (m_importedInterfaces) {
            if (const auto record = m_importedInterfaces->recordFieldNames.find(named->name);
                record != m_importedInterfaces->recordFieldNames.end() &&
                record->second.contains(name)) {
                return true;
            }
        }
    }
    const auto takes = [&](const std::vector<Signature>& signatures) {
        return std::any_of(signatures.begin(), signatures.end(), [&](const Signature& sig) {
            return !sig.params.empty() && argMatchesParam(type, sig.params.front());
        });
    };
    if (const auto functions = m_receiverSignatures.find(name);
        functions != m_receiverSignatures.end() && takes(functions->second)) {
        return true;
    }
    if (const auto user = m_userSignatures.find(name);
        user != m_userSignatures.end() && takes(user->second)) {
        return true;
    }
    return takes(importedCandidateSignatures(name));
}

auto TypeChecker::reportUnmetDemands() -> void {
    for (const auto& call : m_demandedCalls) {
        const auto demands = m_parameterDemands.find(call.key);
        if (demands == m_parameterDemands.end()) {
            continue;
        }
        // A parameter its function settled on a type (`x.label` binds `x` to the
        // one record with a `label`) is checked as any typed argument is.
        const auto signatures = m_userSignatures.find(call.function);
        const auto stillOpen = [&](std::size_t index) {
            return signatures == m_userSignatures.end() ||
                   std::any_of(
                       signatures->second.begin(), signatures->second.end(),
                       [&](const Signature& sig) {
                           return sig.params.size() == call.argTypes.size() &&
                                  index < sig.params.size() &&
                                  containsOpenType(resolve(sig.params[index]));
                       });
        };
        for (const auto& [index, functions] : demands->second) {
            if (index >= call.argTypes.size() || !call.argTypes[index] || !stillOpen(index)) {
                continue;
            }
            // Only an argument whose type is settled: an open one says nothing yet.
            const auto argument = resolve(call.argTypes[index]);
            if (containsOpenType(argument) || std::holds_alternative<UnionType>(argument->kind)) {
                continue;
            }
            for (const auto& function : functions) {
                if (!typeHasFunction(argument, function)) {
                    error(
                        diag::Code::ArgumentLacksFunction, call.location,
                        {{"name", call.function},
                         {"function", function},
                         {"index", std::to_string(index + 1)},
                         {"type", typeToString(argument)}});
                    break;
                }
            }
        }
    }
}

auto TypeChecker::neverMatches(const ast::Pattern& pattern, const TypePtr& given) const -> bool {
    const auto type = given ? resolve(distinctBacking(resolve(given))) : nullptr;
    if (!type) {
        return false;
    }
    if (const auto* either = std::get_if<UnionType>(&type->kind)) {
        return !either->members.empty() &&
               std::all_of(
                   either->members.begin(), either->members.end(),
                   [&](const TypePtr& member) { return neverMatches(pattern, member); });
    }
    if (const auto* receiver = std::get_if<ast::ThisPattern>(&pattern.kind)) {
        return receiver->inner && neverMatches(*receiver->inner, type);
    }
    const auto* primitive = std::get_if<PrimitiveType>(&type->kind);
    if (primitive && primitive->kind == PrimitiveType::Void) {
        return false;
    }
    const auto* named = std::get_if<NamedType>(&type->kind);
    const auto fields = named ? findRecordFields(*named) : m_recordFields.end();
    const bool record = fields != m_recordFields.end();
    const bool number = isNumericType(type);
    const bool tuple = std::holds_alternative<TupleType>(type->kind);
    const bool list = std::holds_alternative<ListType>(type->kind);
    const bool map = std::holds_alternative<MapType>(type->kind);
    const bool function = std::holds_alternative<FuncType>(type->kind);
    // A type with constructors of its own: `Integer?`, `Shape`.
    const auto adt = adtNameOfType(type);

    if (const auto* parts = std::get_if<ast::TuplePattern>(&pattern.kind)) {
        if (!tuple) {
            return number || isNeverTuple(type) || !adt.empty();
        }
        const auto& elements = std::get<TupleType>(type->kind).elements;
        if (elements.size() != parts->elements.size()) {
            return true;
        }
        for (std::size_t i = 0; i < elements.size(); ++i) {
            if (parts->elements[i] && neverMatches(*parts->elements[i], elements[i])) {
                return true;
            }
        }
        return false;
    }
    if (std::holds_alternative<ast::ListPattern>(pattern.kind)) {
        const bool text = primitive && primitive->kind == PrimitiveType::String;
        return number || (primitive && !text) || tuple || map || function || record || !adt.empty();
    }
    if (const auto* written = std::get_if<ast::RecordPattern>(&pattern.kind)) {
        if (record) {
            return std::any_of(
                written->fields.begin(), written->fields.end(), [&](const ast::FieldPattern& f) {
                    return !f.isStringKey && !fields->second.contains(f.name);
                });
        }
        return number || primitive || tuple || list || function;
    }
    if (const auto* constructor = std::get_if<ast::ConstructorPattern>(&pattern.kind)) {
        // A constant's name, or a type's, is no constructor.
        if (m_constantPatterns.contains(&pattern) ||
            !m_adtOfConstructor.contains(constructor->name)) {
            return false;
        }
        if (const auto variants = m_adtVariants.find(adt); variants != m_adtVariants.end()) {
            return std::find(variants->second.begin(), variants->second.end(), constructor->name) ==
                   variants->second.end();
        }
        return number || primitive || tuple || list || map || function || record;
    }
    if (const auto* literal = std::get_if<ast::LiteralPattern>(&pattern.kind)) {
        const auto kind = [&]() -> std::optional<PrimitiveType::Kind> {
            switch (literal->literal.type) {
                case TokenType::String: return PrimitiveType::String;
                case TokenType::Char: return PrimitiveType::Char;
                case TokenType::Atom: return PrimitiveType::Atom;
                case TokenType::True:
                case TokenType::False: return PrimitiveType::Bool;
                case TokenType::Integer:
                case TokenType::Float: return PrimitiveType::Integer;
                default: return std::nullopt;
            }
        }();
        if (!kind) {
            return false;
        }
        if (tuple || map || function || record) {
            return true;
        }
        if (number || *kind == PrimitiveType::Integer) {
            return number != (*kind == PrimitiveType::Integer) && (number || primitive);
        }
        // A Char against a String, as `==` leaves it (checkNeverEqual).
        const auto text = [](PrimitiveType::Kind k) {
            return k == PrimitiveType::Char || k == PrimitiveType::String;
        };
        return primitive && primitive->kind != *kind && !(text(primitive->kind) && text(*kind));
    }
    return false;
}

auto TypeChecker::noClauseMatches(
    const Signature& signature, const std::vector<TypePtr>& argTypes) const -> bool {
    const auto found = m_definitionOfClause.find(signature.clause);
    if (found == m_definitionOfClause.end()) {
        return false;
    }
    const auto& clauses = found->second->clauses;
    return std::all_of(clauses.begin(), clauses.end(), [&](const ast::FunctionClause& clause) {
        // A receiver the clause leaves out is only in the signature.
        if (signature.params.size() < clause.params.size()) {
            return false;
        }
        const auto receiver = signature.params.size() - clause.params.size();
        for (std::size_t i = receiver; i < argTypes.size() && i < signature.params.size(); ++i) {
            const auto& pattern = clause.params[i - receiver].pattern;
            if (pattern && *pattern && neverMatches(**pattern, argTypes[i])) {
                return true;
            }
        }
        return false;
    });
}

// A parameter written as a pattern has no type to check an argument against:
// `let first((a, _)) = a` took `first(5)` and `first((1, 2, 3))`, and BEAM
// failed with `function_clause`. Refused where no clause could match, and no
// other function of the name takes the call either.
auto TypeChecker::reportUnmatchedCalls() -> void {
    std::set<std::tuple<std::string, int, int>> reported;
    for (const auto& call : m_patternCalls) {
        if ((call.call && !m_selectedCallSignatures.contains(call.call)) ||
            !noClauseMatches(call.selected, call.argTypes)) {
            continue;
        }
        const auto takes = [&](const Signature& other) {
            if (other.clause == call.selected.clause ||
                other.params.size() < call.argTypes.size() ||
                other.requiredParams.value_or(other.params.size()) > call.argTypes.size()) {
                return false;
            }
            for (std::size_t i = 0; i < call.argTypes.size(); ++i) {
                if (call.argTypes[i] && !argMatchesParam(call.argTypes[i], other.params[i])) {
                    return false;
                }
            }
            return !noClauseMatches(other, call.argTypes);
        };
        const auto anyTakes = [&](const auto& table) {
            const auto found = table.find(call.name);
            return found != table.end() &&
                   std::any_of(found->second.begin(), found->second.end(), takes);
        };
        if (anyTakes(m_userSignatures) || anyTakes(m_receiverSignatures) ||
            !reported
                 .emplace(std::string(call.location.file), call.location.line, call.location.column)
                 .second) {
            continue;
        }
        std::string arguments;
        for (const auto& argument : call.argTypes) {
            arguments += (arguments.empty() ? "" : ", ") +
                         (argument ? typeToString(resolvedThroughout(argument)) : "_");
        }
        error(
            diag::Code::NoClauseMatchesCall, call.location,
            {{"name", call.name}, {"arguments", arguments}});
        labelLast(
            "", m_definitionOfClause.at(call.selected.clause)->location,
            "`" + call.name + "` is declared here");
    }
}

// A dot call whose NAME is not defined anywhere — the typo case. Both
// backends already fail on it at runtime ("Undefined function: shout for
// String"); saying so at check time is what makes an editor useful, and it is
// the single most common mistake a checker can catch.
//
// Deliberately name-based, not receiver-based: reporting "no such function FOR
// THIS TYPE" would need the receiver's type to be known, and it very often is
// not (a constructor-pattern binding carries none). A name that exists
// somewhere — including on a module-scoped `make` the call cannot see — is
// left to the runtime, which reports it with the receiver's real type.
auto TypeChecker::reportUnknownFunctions() -> void {
    // With no imported interfaces the checker has never been told what the
    // standard library contains, so every prelude function would read as
    // undefined. Analyzers built that way (the tagged-literal validation
    // tests) are asking a different question entirely.
    if (!m_importedInterfaces) {
        m_unresolvedFunctions.clear();
        m_unresolvedFunctionImports.clear();
        return;
    }
    // Is this module named by a `using` in force at the call — directly, as a
    // parent of one, or as a child? `using Data.Set` brings its children
    // within reach too, and being generous here
    // only costs a diagnostic, never a false error. But only the call's own
    // imports count, and only what their `only:`/`except:` let through. The
    // whole program's imports used to: a spec file, which pulls in
    // `Net.HTTP.WebSocket` and with it that module's `using Net.HTTP`, had
    // `Net.HTTP.Server.localAddress` in reach without importing it, as did
    // `using Net.HTTP, only: [Router]`. `running.localAddress` then checked
    // clean as Unknown, and BEAM called the TCP listener's `localAddress`
    // (kexhq/kex#570).
    const std::vector<ImportSelection>* callImports = nullptr;
    auto importedHere = [&](const std::string& moduleName, const std::string& member) {
        if (!callImports) {
            return false;
        }
        auto selected = [](const ImportSelection& import, const std::string& name) {
            return resolve_core::usingSelectsName(name, import.onlyNames, import.exceptNames);
        };
        for (const auto& import : *callImports) {
            const auto& path = import.module;
            if (moduleName == path) {
                if (selected(import, member)) {
                    return true;
                }
            } else if (moduleName.rfind(path + ".", 0) == 0) {
                const auto rest = moduleName.substr(path.size() + 1);
                if (selected(import, rest.substr(0, rest.find('.')))) {
                    return true;
                }
            } else if (path.rfind(moduleName + ".", 0) == 0) {
                return true;
            }
        }
        return false;
    };
    // A module is in reach when the call's imports bring it in, or when it is
    // one of the automatically imported (prelude) ones that need no import.
    auto moduleInReach = [&](const std::string& moduleName, const std::string& member) {
        if (moduleName.empty()) {
            return true;
        }
        if (auto module = m_importedInterfaces->modules.find(moduleName);
            module != m_importedInterfaces->modules.end() && module->second.automaticImport) {
            return true;
        }
        return importedHere(moduleName, member);
    };
    // Could `receiver.function(...)` be a call of this module function?
    const auto mayTakeReceiver = [&](const ImportedFunction& function,
                                     const TypePtr& receiverType) {
        const auto& params = function.signature.params;
        if (params.empty()) {
            // Without its parameters' types, only how many it takes is known.
            return function.backendArity > 0;
        }
        return !receiverType || argMatchesParam(resolve(receiverType), params.front());
    };
    auto knownSomewhere = [&](const std::string& name, bool fieldMayExist,
                              const TypePtr& receiverType) {
        if (m_receiverSignatures.count(name) || m_userSignatures.count(name) ||
            m_annotatedFunctions.count(name) || m_makeFunctionNames.count(name)) {
            return true;
        }
        if (fieldMayExist) {
            for (const auto& [record, fields] : m_recordFields) {
                (void)record;
                if (fields.count(name)) {
                    return true;
                }
            }
        }
        for (const auto& [traitName, trait] : m_traits.all()) {
            // An imported capability synthesizes its interface as a trait
            // (registerCapabilityTraits), so its member names would otherwise
            // vouch for ANY receiver in ANY module: `running.localAddress`
            // checked clean because an unimported `Net.Socket.TCP` declares
            // `localAddress`, defeating `except:` (kexhq/kex#570). Only a
            // capability in reach may suppress the diagnostic. Ordinary traits
            // keep the historical reach-insensitive behavior, and a capability
            // declared by the program itself (short name, never dotted) is
            // trivially in reach.
            if (traitName.find('.') != std::string::npos && m_capabilities.count(traitName) > 0 &&
                !moduleInReach(traitName, name)) {
                continue;
            }
            // Nor may a trait vouch for a receiver whose type is known and
            // does not implement it: `message` is Errorable's, so
            // `result.message` on a Result checked clean, then died with
            // `if_clause` on BEAM (kexhq/kex#738). A receiver that may be
            // anything (fieldMayExist) keeps the name-only answer.
            if (!fieldMayExist && receiverType && !m_traits.satisfies(receiverType, traitName)) {
                continue;
            }
            for (const auto& required : trait.requiredFunctions) {
                if (required.name == name) {
                    return true;
                }
            }
            for (const auto& defaulted : trait.defaultFunctions) {
                if (defaulted == name) {
                    return true;
                }
            }
        }
        if (m_importedInterfaces) {
            // `receiverFunctions` is a flat, name-indexed copy of every
            // module member that can be reached through a receiver, opt-in
            // modules included — `ImportedFunction::sourceModule` is kept
            // precisely so lexical `using` policy still applies to it. It was
            // not applied here, so ANY member name of ANY known module passed
            // as a function on ANY receiver: `box.sha256`, `box.shiftLeft(1)`,
            // `Headers.empty.set("a", "b")` all checked clean and then died at
            // runtime with "Undefined function" (rodolfo docs/kex-issues.md #5).
            if (auto providers = m_importedInterfaces->receiverFunctions.find(name);
                providers != m_importedInterfaces->receiverFunctions.end() &&
                std::any_of(
                    providers->second.begin(), providers->second.end(),
                    [&](const ImportedFunction& provider) {
                        return moduleInReach(provider.sourceModule, name);
                    })) {
                return true;
            }
            for (const auto& [moduleName, module] : m_importedInterfaces->modules) {
                // Only a module whose members COULD be in scope may suppress
                // the diagnostic. Every known module used to, imported or not,
                // so any member name of any opt-in stdlib module passed as a
                // function on any receiver: `box.sha256`, `box.shiftLeft(1)`,
                // `headers.set("a", "b")` all checked clean and then died at
                // runtime with "Undefined function" (rodolfo docs/kex-issues.md
                // #5). A module the call's own imports bring in still
                // suppresses — and so does the file-level prelude, whose
                // functions are named bare. Not another automatically imported
                // module (Assert, Process): its functions are named through it
                // (`Assert.ok(r)`), never on a receiver, so its `ok` let
                // `Float.parse(s).ok` check clean and fail on both backends.
                if (!moduleName.empty() && moduleName != kFileLevelPreludeModule &&
                    !importedHere(moduleName, name)) {
                    continue;
                }
                // Nor one whose functions of the name take another type: the
                // call had them as its candidates (usingImportedFunctions), and
                // `5.sequence` under `using Algebra` or `"a".and(1)` under
                // `using Bits` checked clean, then failed as an undefined
                // function.
                if (const auto functions = module.exports.find(name);
                    functions != module.exports.end() &&
                    std::ranges::any_of(functions->second, [&](const ImportedFunction& function) {
                        return mayTakeReceiver(function, receiverType);
                    })) {
                    return true;
                }
            }
            if (fieldMayExist) {
                for (const auto& [record, fields] : m_importedInterfaces->recordFieldNames) {
                    (void)record;
                    if (fields.count(name)) {
                        return true;
                    }
                }
            }
        }
        return false;
    };
    for (size_t i = 0; i < m_unresolvedFunctions.size(); ++i) {
        const auto& unresolved = m_unresolvedFunctions[i];
        callImports =
            i < m_unresolvedFunctionImports.size() ? &m_unresolvedFunctionImports[i] : nullptr;
        // An opt-in module out of scope adds it: say which `using` it lacks.
        if (!unresolved.optInModule.empty()) {
            error(
                diag::Code::ReceiverFunctionNotUsed, unresolved.location,
                {{"name", unresolved.name},
                 {"receiver", unresolved.receiver},
                 {"module", unresolved.optInModule}});
            continue;
        }
        // Checked here, not at the call: the guess may come later in the file.
        if (knownSomewhere(
                unresolved.name,
                unresolved.fieldMayExist || m_guessedReceiverTypes.count(unresolved.receiver),
                unresolved.receiverType)) {
            continue;
        }
        // A record that lacks the field, where a function of that name
        // exists for other types only (`person.name`, `name` being
        // Weekday's): what is wrong is the field, not that function.
        if (const auto* named =
                unresolved.receiverType && m_importedInterfaces &&
                        m_importedInterfaces->receiverFunctions.contains(unresolved.name)
                    ? std::get_if<NamedType>(&resolve(unresolved.receiverType)->kind)
                    : nullptr) {
            if (const auto record = findRecordFields(*named);
                record != m_recordFields.end() && !record->second.contains(unresolved.name)) {
                std::vector<std::string> available;
                for (const auto& [field, _] : record->second) {
                    available.push_back(field);
                }
                std::sort(available.begin(), available.end());
                std::string fields;
                for (const auto& field : available) {
                    fields += (fields.empty() ? "" : ", ") + field;
                }
                if (fields.empty()) {
                    error(
                        diag::Code::RecordHasNoFieldsAtAll, unresolved.receiverLocation,
                        {{"record", named->name}, {"field", unresolved.name}});
                } else {
                    error(
                        diag::Code::RecordHasNoFieldListed, unresolved.receiverLocation,
                        {{"record", named->name}, {"field", unresolved.name}, {"fields", fields}});
                }
                continue;
            }
        }
        if (unresolved.receiver.empty() || unresolved.receiver == kex::names::kUnknownType) {
            error(
                diag::Code::UndefinedReceiverFunction, unresolved.location,
                {{"name", unresolved.name}});
        } else {
            error(
                diag::Code::UndefinedFunctionFor, unresolved.location,
                {{"name", unresolved.name}, {"receiver", unresolved.receiver}});
        }
    }
    m_unresolvedFunctions.clear();
    m_unresolvedFunctionImports.clear();
}

// `namesOnly` runs the same traversal for its record IDENTITIES alone. Type
// aliases are registered before field types can be resolved (a field may BE an
// alias), yet an alias body names records too — so the names have to exist
// first, and the field types are filled in on the second pass.
auto TypeChecker::registerRecordFields(const ast::Program& program, bool namesOnly) -> void {
    // The unique-suffix guesses (resolveRecordName) depend on the records known.
    m_recordSuffixes.clear();
    auto registerRecord = [&](const ast::RecordDef& record,
                              const std::string& owner = std::string{}) {
        const auto name = owner.empty() ? record.name : owner + "." + record.name;
        auto& fields = m_recordFields[name];
        auto& order = m_recordFieldOrder[name];
        m_programRecords.insert(name);
        m_declaredTypeArity[name] = record.typeParams.size();
        if (namesOnly) {
            return;
        }
        const auto previousModule = m_currentModulePath;
        m_currentModulePath = owner;
        // A field's type is written against the names its module imported.
        const auto previousImports = m_declarationImports;
        if (auto imports = m_recordImports.find(&record); imports != m_recordImports.end()) {
            m_declarationImports = imports->second;
        }
        // `record Box<A>` binds A to the parameter slot -1 for the whole
        // declaration, the convention `substituteInterfaceGenerics` reads and
        // the one the KexI reader rebuilds imported records with. A map
        // shared across ALL records — which this used to be — did neither:
        // every record's `A` collapsed onto one fresh positive TypeVar, so a
        // field's element type could never be recovered from a receiver's
        // type arguments (kexhq/kex#203).
        std::unordered_map<std::string, TypePtr> generics;
        for (size_t i = 0; i < record.typeParams.size(); ++i) {
            generics[record.typeParams[i]] = Type::genericLetter(-static_cast<int>(i + 1));
        }
        order.clear();
        for (const auto& field : record.fields) {
            auto fieldType = field.type ? resolveTypeExpr(*field.type, generics) : Type::unknown();
            fields[field.name] = fieldType;
            order.push_back(field.name);
            if ((!field.defaultValue || !*field.defaultValue) &&
                !std::holds_alternative<OptionalType>(fieldType->kind)) {
                m_requiredRecordFields[name].insert(field.name);
            }
        }
        m_currentModulePath = previousModule;
        m_declarationImports = previousImports;
    };
    std::function<void(const ast::ModuleDef&)> registerModule;
    registerModule = [&](const ast::ModuleDef& module) {
        for (const auto& item : module.body) {
            std::visit(
                [&](const auto& node) {
                    using T = std::decay_t<decltype(node)>;
                    if constexpr (std::is_same_v<T, std::unique_ptr<ast::RecordDef>>) {
                        if (node) {
                            registerRecord(*node, module.name);
                        }
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::VisibilityBlock>>) {
                        // A `private do ... end` record is still the module's own
                        // record, and its identity has to be the qualified one its
                        // module constructs.
                        if (!node) {
                            return;
                        }
                        for (const auto& visible : node->items) {
                            if (const auto* record =
                                    std::get_if<std::unique_ptr<ast::RecordDef>>(&visible);
                                record && *record) {
                                registerRecord(**record, module.name);
                            }
                        }
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::ModuleDef>>) {
                        if (node) {
                            registerModule(*node);
                        }
                    }
                },
                item);
        }
    };
    for (const auto& item : program.items) {
        std::visit(
            [&](const auto& node) {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, std::unique_ptr<ast::RecordDef>>) {
                    if (node) {
                        registerRecord(*node);
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::VisibilityBlock>>) {
                    if (!node) {
                        return;
                    }
                    for (const auto& visible : node->items) {
                        if (const auto* record =
                                std::get_if<std::unique_ptr<ast::RecordDef>>(&visible);
                            record && *record) {
                            registerRecord(**record);
                        }
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::ModuleDef>>) {
                    if (node) {
                        registerModule(*node);
                    }
                }
            },
            item);
    }
}

auto TypeChecker::reachImportedAlias(const std::vector<std::string>& written) const -> AliasReach {
    AliasReach reach;
    if (written.empty() || m_moduleAliasMembers.empty()) {
        return reach;
    }
    const auto& name = written.back();
    const bool bare = written.size() == 1;
    // The alias `module` declares under the written name.
    const auto declaredBy = [&](const std::string& module) -> const std::string* {
        const auto members = m_moduleAliasMembers.find(module);
        if (members == m_moduleAliasMembers.end()) {
            return nullptr;
        }
        const auto alias = members->second.find(name);
        if (alias == members->second.end() || alias->second == m_aliasBeingNamed ||
            !aliasVisible(alias->second)) {
            return nullptr;
        }
        return &alias->second;
    };
    // The module the written qualifier names below `base`: `Inner.Tick`
    // below `Outer` is `Outer.Inner`'s, `M.Tick` under `using Mock, as: M`
    // is `Mock`'s (the alias segment skipped).
    const auto qualifierBelow = [&](std::string base, std::size_t from) {
        for (auto segment = written.begin() + static_cast<std::ptrdiff_t>(from);
             segment + 1 != written.end(); ++segment) {
            base = kex::mangle::qualify(base, *segment);
        }
        return base;
    };
    // An enclosing module's own, innermost first; qualified, the module the
    // qualifier names from there, or from the top as written.
    for (auto scope = m_currentModulePath;; scope = kex::mangle::scopeOf(scope)) {
        if (const auto* identity = declaredBy(bare ? scope : qualifierBelow(scope, 0))) {
            reach.identity = *identity;
            return reach;
        }
        if (scope.empty()) {
            break;
        }
    }
    if (bare) {
        // A module every program has.
        std::vector<std::string> automatic;
        for (const auto& module : m_automaticAliasModules) {
            if (const auto* identity = declaredBy(module)) {
                automatic.push_back(*identity);
            }
        }
        if (automatic.size() == 1) {
            reach.identity = automatic.front();
            return reach;
        }
    }
    // The `using`s in reach: bare as one imports the name, qualified
    // through its `as:` name or below the module it names.
    std::set<std::string> found;
    const auto through = [&](const ImportSelection& import) {
        const std::string* identity = nullptr;
        if (bare) {
            if (resolve_core::usingImportsNames(import.alias, import.onlyNames) &&
                resolve_core::usingSelectsName(name, import.onlyNames, import.exceptNames)) {
                identity = declaredBy(import.module);
            }
        } else if (import.alias) {
            if (written.front() == *import.alias) {
                identity = declaredBy(qualifierBelow(import.module, 1));
            }
        } else if (resolve_core::usingSelectsName(
                       written.front(), import.onlyNames, import.exceptNames)) {
            identity = declaredBy(qualifierBelow(import.module, 0));
        }
        if (identity) {
            found.insert(*identity);
        }
    };
    for (const auto& import : m_declarationImports) {
        through(import);
    }
    for (const auto& scope : m_importScopeStack) {
        for (const auto& import : scope) {
            through(import);
        }
    }
    if (found.size() == 1) {
        reach.identity = *found.begin();
        return reach;
    }
    // Written bare and reached nowhere: the modules that declare it.
    if (bare) {
        for (const auto& [module, members] : m_moduleAliasMembers) {
            if (const auto alias = members.find(name); alias != members.end() &&
                                                       alias->second != m_aliasBeingNamed &&
                                                       aliasVisible(alias->second)) {
                reach.unreached.push_back(alias->second);
            }
        }
        std::sort(reach.unreached.begin(), reach.unreached.end());
    }
    return reach;
}

auto TypeChecker::importedAliasReached(const std::vector<std::string>& written) const -> TypePtr {
    if (const auto reach = reachImportedAlias(written); reach.identity) {
        return aliasBody(*reach.identity);
    }
    return nullptr;
}

auto TypeChecker::aliasBody(const std::string& identity) const -> TypePtr {
    const auto alias = m_typeAliases.find(identity);
    return alias == m_typeAliases.end() ? Type::named(identity) : alias->second;
}

auto TypeChecker::aliasVisible(const std::string& identity) const -> bool {
    const auto alias = m_programAliases.find(identity);
    if (alias == m_programAliases.end()) {
        return true;
    }
    // One at the top level of a file is not what a module in another file
    // means by a prelude alias's name.
    if (alias->second.module.empty() && m_typeAliases.contains(preludeRecordKey(identity))) {
        const auto module = m_moduleFiles.find(m_currentModulePath);
        return module == m_moduleFiles.end() || module->second == alias->second.file;
    }
    if (!alias->second.isPrivate) {
        return true;
    }
    for (auto scope = m_currentModulePath;; scope = kex::mangle::scopeOf(scope)) {
        if (scope == alias->second.module) {
            return true;
        }
        if (scope.empty()) {
            return false;
        }
    }
}

auto TypeChecker::privateAliasElsewhere(const std::string& name) const -> bool {
    // A type of that name in an enclosing module is the one meant.
    for (auto scope = m_currentModulePath;; scope = kex::mangle::scopeOf(scope)) {
        if (m_moduleTypeIdentities.count(kex::mangle::qualify(scope, name))) {
            return false;
        }
        if (scope.empty()) {
            break;
        }
    }
    return std::any_of(m_programAliases.begin(), m_programAliases.end(), [&](const auto& alias) {
        return alias.second.name == name && alias.second.isPrivate && !aliasVisible(alias.first);
    });
}

auto TypeChecker::aliasNamed(const std::string& written) const -> std::optional<std::string> {
    if (auto reach = reachImportedAlias(kex::mangle::segmentsOf(written)); reach.identity) {
        return reach.identity;
    }
    // The prelude's own, which every module sees.
    if (auto prelude = preludeRecordKey(written); m_typeAliases.contains(prelude)) {
        return prelude;
    }
    if (m_typeAliases.contains(written) && written != m_aliasBeingNamed) {
        return written;
    }
    return std::nullopt;
}

auto TypeChecker::qualifiedNominalType(const std::string& qualified) const
    -> std::optional<std::string> {
    auto nominal = [&](const std::string& candidate) {
        return m_recordFields.count(candidate) || m_adtVariants.count(candidate) ||
               (m_importedInterfaces && m_importedInterfaces->recordArities.count(candidate));
    };
    // The spelling in full names exactly one type, whatever the module being
    // checked declares under the same last segment. An opaque `type` a module
    // declares is named by its identity too: `Process.Shared<String>` resolved
    // to a bare `Shared`, which `make Shared<X>` in `Process` does not answer,
    // so `site.get` was an `A?`.
    if (nominal(qualified) || m_opaqueModuleTypes.count(qualified) ||
        (m_importedInterfaces && m_importedInterfaces->typeNames.count(qualified))) {
        return qualified;
    }
    auto resolved = resolveRecordName(qualified);
    if (nominal(resolved)) {
        return resolved;
    }
    // A path relative to where it is written: an enclosing module's
    // (`Inner.Box` inside `module Outer`), or one a `using` reaches
    // (`Server.Running` under `using Net.HTTP`, `H.Server.Running` under
    // `using Net.HTTP, as: H`). An opaque `type` is a type here as much as a
    // record. Exactly one meaning, or none.
    const auto declared = [&](const std::string& candidate) {
        return nominal(candidate) || m_moduleTypeIdentities.count(candidate) ||
               m_declaredTypeNames.count(candidate) ||
               (m_importedInterfaces && m_importedInterfaces->typeNames.count(candidate));
    };
    std::set<std::string> found;
    for (auto scope = m_currentModulePath; !scope.empty();) {
        if (const auto candidate = scope + "." + qualified; declared(candidate)) {
            found.insert(candidate);
            break;
        }
        const auto dot = scope.rfind('.');
        if (dot == std::string::npos) {
            break;
        }
        scope.resize(dot);
    }
    const auto through = [&](const ImportSelection& import) {
        if (import.alias) {
            if (qualified.starts_with(*import.alias + ".")) {
                if (const auto candidate = import.module + qualified.substr(import.alias->size());
                    declared(candidate)) {
                    found.insert(candidate);
                }
            }
            return;
        }
        if (const auto candidate = import.module + "." + qualified; declared(candidate)) {
            found.insert(candidate);
        }
    };
    for (const auto& import : m_declarationImports) {
        through(import);
    }
    for (const auto& scope : m_importScopeStack) {
        for (const auto& import : scope) {
            through(import);
        }
    }
    if (found.size() == 1) {
        return *found.begin();
    }
    return std::nullopt;
}

auto TypeChecker::lacksBuiltinOperator(const TypePtr& type, const std::string& op) const -> bool {
    // A tuple, map, optional, open record or function has no arithmetic,
    // order or negation; a list only concatenates. The walker said "Cannot
    // add Tuple and Tuple" at run time, BEAM `function_clause`.
    if (std::holds_alternative<TupleType>(type->kind) ||
        std::holds_alternative<MapType>(type->kind) ||
        std::holds_alternative<RecordType>(type->kind) ||
        std::holds_alternative<OptionalType>(type->kind) ||
        std::holds_alternative<FuncType>(type->kind)) {
        return true;
    }
    if (std::holds_alternative<ListType>(type->kind)) {
        return op != "+";
    }
    // A distinct type keeps exactly the operators of what it erases to:
    // `distinct type Cash = Integer` adds, `= (Number, Number)` does not.
    if (const auto backing = distinctBacking(type); backing && !typesEqual(backing, type)) {
        return lacksBuiltinOperator(backing, op);
    }
    if (const auto* bound = std::get_if<ConstrainedType>(&type->kind)) {
        const auto* trait = m_traits.lookup(bound->traitName);
        return trait && !primitiveNumberTrait(trait->name);
    }
    const auto* named = std::get_if<NamedType>(&type->kind);
    if (!named) {
        return false;
    }
    // Imported ones too: `Duration * Duration` has no operator in the
    // prelude, and died at run time like any record of the program's own.
    const auto name = resolveRecordName(named->name);
    if (m_recordFields.count(name) > 0 || m_adtVariants.count(name) > 0 ||
        (m_importedInterfaces && m_importedInterfaces->recordArities.count(name) > 0)) {
        return true;
    }
    const auto* trait = m_traits.lookup(named->name);
    return trait && !primitiveNumberTrait(trait->name);
}

auto TypeChecker::traitDeclaresOperator(const TypePtr& type, const std::string& op) const -> bool {
    const auto* bound = std::get_if<ConstrainedType>(&type->kind);
    const auto* named = std::get_if<NamedType>(&type->kind);
    if (!bound && !named) {
        return false;
    }
    if (const auto* trait = m_traits.lookup(bound ? bound->traitName : named->name)) {
        for (const auto& required : trait->requiredFunctions) {
            if (required.name == op) {
                return true;
            }
        }
        return std::find(trait->defaultFunctions.begin(), trait->defaultFunctions.end(), op) !=
               trait->defaultFunctions.end();
    }
    return m_traits.declaresFunction(m_traits.implementorKey(type), op);
}

auto TypeChecker::constructorPatternType(const ast::Pattern& pattern) const -> std::string {
    const auto* ctor = std::get_if<ast::ConstructorPattern>(&pattern.kind);
    // A module's own constructor is not the top-level one its spelling names;
    // the parameter is left to its declaration.
    if (ctor && ctor->module.empty() && enclosingModuleConstructor(ctor->name)) {
        return {};
    }
    const auto owner = ctor ? m_adtOfConstructor.find(ctor->name) : m_adtOfConstructor.end();
    if (owner == m_adtOfConstructor.end()) {
        return {};
    }
    // Only a type without parameters: `Just(x)` says nothing of the `T` in
    // `T?`, which a bare name would lose.
    if (const auto arity = m_declaredTypeArity.find(owner->second);
        arity != m_declaredTypeArity.end() && arity->second > 0) {
        return {};
    }
    if (m_importedInterfaces) {
        if (const auto arity = m_importedInterfaces->typeArities.find(owner->second);
            arity != m_importedInterfaces->typeArities.end() && arity->second > 0) {
            return {};
        }
    }
    return owner->second;
}

auto TypeChecker::outOfStack(SourceLocation location) -> bool {
    if (!kex::stack::nearEnd()) {
        return false;
    }
    // Once: the frames unwinding past this one would each say it again.
    if (!m_reportedOutOfStack) {
        m_reportedOutOfStack = true;
        error(diag::Code::NestedTooDeepToCheck, location);
    }
    return true;
}

auto TypeChecker::traitOperatorResult(
    const TypePtr& receiver, const std::string& op, const TypePtr& right, SourceLocation loc)
    -> TypePtr {
    const auto* bound = std::get_if<ConstrainedType>(&receiver->kind);
    const auto* named = std::get_if<NamedType>(&receiver->kind);
    const auto* trait = bound   ? m_traits.lookup(bound->traitName)
                        : named ? m_traits.lookup(named->name)
                                : nullptr;
    if (!trait) {
        return nullptr;
    }
    for (const auto& required : trait->requiredFunctions) {
        if (required.name != op || requirementArity(required) != 2 || !required.result) {
            continue;
        }
        // A receiver written as the trait is SOME type that implements it, and
        // a requirement that takes `This` can meet a different one there
        // (`first + second` on two `Addable` values). `A is Addable` is one type.
        if (const auto only = traitOnlyValue(receiver);
            !only.empty() && isThisPlaceholder(required.params.back())) {
            error(
                diag::Code::TraitValueOperand, loc,
                {{"operator", op},
                 {"left", typeToString(receiver)},
                 {"right", typeToString(resolve(right))},
                 {"trait", only}});
            return Type::unknown();
        }
        const auto taken = resolve(bindThis(required.params.back(), receiver));
        if (isConcreteOrBound(taken) && !argMatchesParam(right, taken)) {
            error(
                diag::Code::NoOverloadArgumentMismatch, loc,
                {{"name", op},
                 {"index", "2"},
                 {"expected", typeToString(taken)},
                 {"actual", typeToString(resolve(right))},
                 {"signatures", ""}});
            return Type::unknown();
        }
        return bindThis(required.result, receiver);
    }
    return nullptr;
}

auto TypeChecker::unaryOperatorResult(const ast::Expr& expr, const TypePtr& operand) -> TypePtr {
    const std::string op = "-";
    if (std::holds_alternative<TypeVar>(operand->kind) ||
        std::holds_alternative<UnknownType>(operand->kind) ||
        (std::holds_alternative<PrimitiveType>(operand->kind) && isNumericType(operand))) {
        return nullptr;
    }
    // Only the receiver: `let -()`, or `- : This -> This`.
    const auto unary = [&](const Signature& signature) {
        if (signature.params.size() != 1) {
            return false;
        }
        const auto receiver = resolve(signature.params.front());
        return !std::holds_alternative<TypeVar>(receiver->kind) &&
               !std::holds_alternative<UnknownType>(receiver->kind) &&
               argMatchesParam(operand, receiver);
    };
    const auto decide = [&](const Signature& signature, const ImportedFunction* imported) {
        DecidedCall decided{CallKind::Operator, typeToString(operand), op};
        if (imported) {
            decided.backendModule = imported->backendModule;
            decided.function = imported->backendFunction;
        }
        m_decidedCalls[&expr] = std::move(decided);
        return signature.result ? bindThis(signature.result, operand) : Type::unknown();
    };
    if (const auto local = m_receiverSignatures.find(op); local != m_receiverSignatures.end()) {
        for (const auto& signature : local->second) {
            if (unary(signature)) {
                return decide(signature, nullptr);
            }
        }
    }
    for (const auto* imported : importedCandidates(op, operand)) {
        if (unary(imported->signature)) {
            return decide(imported->signature, imported);
        }
    }
    // A trait's requirement, answered by the value's type when it runs.
    const auto* bound = std::get_if<ConstrainedType>(&operand->kind);
    const auto* named = std::get_if<NamedType>(&operand->kind);
    if (const auto* trait = bound   ? m_traits.lookup(bound->traitName)
                            : named ? m_traits.lookup(named->name)
                                    : nullptr) {
        for (const auto& required : trait->requiredFunctions) {
            if (required.name == op && requirementArity(required) == 1) {
                m_decidedCalls[&expr] = {CallKind::Dispatch, {}, op};
                return required.result ? bindThis(required.result, operand) : Type::unknown();
            }
        }
    }
    return nullptr;
}

auto TypeChecker::declaresOperatorFor(const TypePtr& type, const std::string& op) const -> bool {
    if (traitDeclaresOperator(type, op)) {
        return true;
    }
    auto owns = [&](const Signature& signature) {
        if (signature.params.size() != 2) {
            return false;
        }
        const auto receiver = resolve(signature.params[0]);
        return !std::holds_alternative<TypeVar>(receiver->kind) &&
               !std::holds_alternative<UnknownType>(receiver->kind) &&
               argMatchesParam(type, signature.params[0]);
    };
    if (auto local = m_receiverSignatures.find(op); local != m_receiverSignatures.end()) {
        if (std::any_of(local->second.begin(), local->second.end(), owns)) {
            return true;
        }
    }
    const auto imported = importedCandidateSignatures(op);
    return std::any_of(imported.begin(), imported.end(), owns);
}

auto TypeChecker::recordThroughAlias(const std::string& written) const -> TypePtr {
    // The alias an annotation naming `written` reaches, then a qualified
    // spelling's nominal identity.
    TypePtr target;
    if (const auto alias = aliasNamed(written)) {
        target = aliasBody(*alias);
    } else if (written.find('.') != std::string::npos) {
        if (const auto nominal = qualifiedNominalType(written)) {
            target = Type::named(*nominal);
        }
    }
    if (!target) {
        return nullptr;
    }
    return recordTarget(target);
}

auto TypeChecker::recordTarget(const TypePtr& type) const -> TypePtr {
    const auto target = expandTypeAliases(type);
    const auto* named = std::get_if<NamedType>(&target->kind);
    if (!named || !named->variant.empty()) {
        return nullptr;
    }
    const bool isRecord =
        m_recordFields.count(named->name) ||
        (m_importedInterfaces && m_importedInterfaces->recordArities.count(named->name));
    return isRecord ? target : nullptr;
}

auto TypeChecker::recordBehindDistinct(const TypePtr& type) const -> TypePtr {
    const auto backing = distinctBacking(type);
    if (!backing || typesEqual(backing, type)) {
        return type;
    }
    if (const auto record = recordTarget(backing)) {
        return record;
    }
    return type;
}

auto TypeChecker::distinctOverRecord(const std::string& written) const
    -> std::optional<DistinctRecord> {
    // The identity an annotation spelling `written` resolves to, so the
    // construction's type is the annotation's.
    auto found = m_distinctTypes.find(resolveDistinctName(written));
    if (const auto dot = written.rfind('.');
        found == m_distinctTypes.end() && dot != std::string::npos) {
        found = m_distinctTypes.find(resolveDistinctName(written.substr(dot + 1)));
    }
    if (found == m_distinctTypes.end() || !found->second.backingType) {
        return std::nullopt;
    }
    const auto record = recordTarget(found->second.backingType);
    if (!record) {
        return std::nullopt;
    }
    return DistinctRecord{found->first, found->second.typeParams.size(), record};
}

auto TypeChecker::importClaim(const ImportSelection& import) -> ImportClaim {
    if (!import.onlyNames.empty()) {
        return ImportClaim::Named;
    }
    return import.alias ? ImportClaim::AliasOnly : ImportClaim::Whole;
}

auto TypeChecker::anyImport(const std::function<bool(const ImportSelection&)>& visit) const
    -> bool {
    for (const auto claim : {ImportClaim::Named, ImportClaim::Whole, ImportClaim::AliasOnly}) {
        const auto asked = [&](const ImportSelection& import) {
            return importClaim(import) == claim && visit(import);
        };
        for (auto scope = m_importScopeStack.rbegin(); scope != m_importScopeStack.rend();
             ++scope) {
            if (std::any_of(scope->rbegin(), scope->rend(), asked)) {
                return true;
            }
        }
        if (std::any_of(m_declarationImports.rbegin(), m_declarationImports.rend(), asked)) {
            return true;
        }
    }
    return false;
}

auto TypeChecker::isRecordOrAdt(const std::string& identity) const -> bool {
    return m_recordFields.count(identity) || m_adtVariants.count(identity) ||
           (m_importedInterfaces && m_importedInterfaces->recordArities.count(identity));
}

auto TypeChecker::ambiguousRecordImport(const std::string& name) const
    -> std::optional<std::pair<std::string, std::string>> {
    const auto exists = [&](const std::string& candidate) { return isRecordOrAdt(candidate); };
    if (isRecordOrAdt(name) || resolve_core::resolveInScopes(m_currentModulePath, name, exists)) {
        return std::nullopt;
    }
    std::optional<std::pair<std::string, std::string>> ambiguous;
    const ImportSelection* first = nullptr;
    anyImport([&](const ImportSelection& import) {
        if (importClaim(import) == ImportClaim::AliasOnly ||
            (first && importClaim(import) != importClaim(*first))) {
            return true;
        }
        if (!isRecordOrAdt(import.module + "." + name) ||
            !resolve_core::usingSelectsName(name, import.onlyNames, import.exceptNames)) {
            return false;
        }
        if (!first) {
            first = &import;
            return false;
        }
        if (first->module == import.module) {
            return false;
        }
        // The walk goes from the last `using` back.
        ambiguous = {import.module, first->module};
        return true;
    });
    return ambiguous;
}

auto TypeChecker::resolveRecordName(const std::string& name) const -> std::string {
    // ADTs share the records' identity rule: one declared inside
    // `module Kex` is `Kex.Backend`, so it can never be mistaken for a
    // same-spelled type or constructor declared anywhere else.
    auto recordExists = [&](const std::string& candidate) { return isRecordOrAdt(candidate); };
    // So does an opaque `type` an enclosing module declares: `make Cell<X>` in
    // `module Store` is `Store.Cell`'s block, where `this` was a bare `Cell`
    // that no `Store.Cell` value matched.
    if (auto scoped = resolve_core::resolveInScopes(
            m_currentModulePath, name, [&](const std::string& candidate) {
                return recordExists(candidate) || m_opaqueModuleTypes.count(candidate);
            })) {
        return *scoped;
    }
    auto importedRecord = [&](const ImportSelection& import) -> std::optional<std::string> {
        const auto candidate = import.module + "." + name;
        if (!recordExists(candidate)) {
            return std::nullopt;
        }
        if (!resolve_core::usingSelectsName(name, import.onlyNames, import.exceptNames)) {
            return std::nullopt;
        }
        return candidate;
    };
    // `using Live.Session, only: [Session]` names its Session, whichever line
    // comes last: a `using Other` after it took the name (kexhq/kex#447).
    std::optional<std::string> imported;
    anyImport([&](const ImportSelection& import) {
        imported = importedRecord(import);
        return imported.has_value();
    });
    if (imported) {
        return *imported;
    }
    // A record declared in this file under the bare name owns that name. The
    // last-ditch suffix scan below guesses at a module nobody imported, and a
    // guess must never outrank a declaration sitting in front of the user:
    // stdlib records live in m_importedInterfaces whether or not they were
    // imported, so `record Request` in a plain script resolved to
    // `Net.HTTP.Request` and reported its fields instead.
    // So does any other type declared under that name: an alias (`type Name
    // = String`), a trait, a distinct type.
    if (m_recordFields.count(name) || m_adtVariants.count(name) || aliasNamed(name) ||
        m_traits.get(name) || m_distinctTypes.count(name)) {
        return name;
    }
    {
        auto [cached, fresh] = m_recordSuffixes.try_emplace(name);
        if (fresh) {
            // Records only, this program's and imported ones alike: a module
            // ADT is never guessed at: an unimported `Message` must not become
            // Net.HTTP.WebSocket.Message over a local `type Message = :hello`
            // that is resolved after this.
            const auto suffix = "." + name;
            for (const auto& [record, _] : m_recordFields) {
                if (record.ends_with(suffix)) {
                    cached->second.push_back(record);
                }
            }
            std::sort(cached->second.begin(), cached->second.end());
        }
        // Among the records a short name reaches here: an imported module's
        // only under a `using` that loads it (shortTypeNameReaches). `Input`
        // with no `using Parsing` is no `Parsing.Input`.
        std::optional<std::string> unique;
        for (const auto& record : cached->second) {
            if (!shortTypeNameReaches(record)) {
                continue;
            }
            // Ambiguous answers the bare name at once, as it always has; no
            // match goes on to the aliases below.
            if (unique) {
                return name;
            }
            unique = record;
        }
        if (unique) {
            return *unique;
        }
    }
    // A leading portion of `name` is a KNOWN ALIAS (`using Geometry, as:
    // Geo`) — a "Geo.Circle" reference names the record its TARGET module
    // registers as "Geometry.Circle", not "Geo.Circle" literally. Longest
    // prefix first, matching every lookup above (most specific wins).
    // Checked last: an unaliased, directly-registered name always wins
    // first (see the declaration-precedence comment above) — construction
    // through the alias otherwise inferred a DIFFERENT type ("Geo.Circle")
    // than the SAME record's field/function-derived type elsewhere
    // ("Geometry.Circle"), so passing one to a function expecting the
    // other was rejected as a type mismatch despite being the identical
    // value (kexhq/kex#alias).
    if (const auto dot = name.rfind('.'); dot != std::string::npos) {
        auto aliasFor = [&](const std::string& prefix) -> std::optional<std::string> {
            for (auto scope = m_importScopeStack.rbegin(); scope != m_importScopeStack.rend();
                 ++scope) {
                for (auto import = scope->rbegin(); import != scope->rend(); ++import) {
                    if (import->alias && *import->alias == prefix) {
                        return import->module;
                    }
                }
            }
            for (auto import = m_declarationImports.rbegin(); import != m_declarationImports.rend();
                 ++import) {
                if (import->alias && *import->alias == prefix) {
                    return import->module;
                }
            }
            if (auto reexport = m_moduleReexports.find(prefix);
                reexport != m_moduleReexports.end()) {
                return reexport->second;
            }
            return std::nullopt;
        };
        for (size_t prefixEnd = dot; prefixEnd != std::string::npos;
             prefixEnd = prefixEnd == 0 ? std::string::npos : name.rfind('.', prefixEnd - 1)) {
            if (auto target = aliasFor(name.substr(0, prefixEnd))) {
                const auto aliased = *target + name.substr(prefixEnd);
                if (recordExists(aliased)) {
                    return aliased;
                }
            }
        }
    }
    return name;
}

auto TypeChecker::shortNameReaches(const std::string& module) const -> bool {
    if (!m_importedInterfaces) {
        return true;
    }
    const auto found = m_importedInterfaces->modules.find(module);
    if (found == m_importedInterfaces->modules.end()) {
        return true;
    }
    if (found->second.automaticImport || withinModule(module) || m_localModules.contains(module)) {
        return true;
    }
    // Any `using` of the program, wherever it is written: loading is not
    // scoped, the runtimes load a module for the whole program.
    const auto& unit = found->second.unit;
    return std::any_of(
        m_importedModulePaths.begin(), m_importedModulePaths.end(), [&](const auto& named) {
            if (module == named || module.starts_with(named + ".")) {
                return true;
            }
            if (unit.empty()) {
                return false;
            }
            const auto imported = m_importedInterfaces->modules.find(named);
            return imported != m_importedInterfaces->modules.end() && imported->second.unit == unit;
        });
}

auto TypeChecker::moduleNameReaches(const std::string& module) const -> bool {
    if (withinModule(module)) {
        return true;
    }
    const auto fileOf = [&](const std::string& path) -> std::string {
        const auto found = m_moduleFiles.find(path);
        return found == m_moduleFiles.end() ? std::string{} : found->second;
    };
    const auto unitOf = [&](const std::string& path) -> std::string {
        if (!m_importedInterfaces) {
            return {};
        }
        const auto found = m_importedInterfaces->modules.find(path);
        return found == m_importedInterfaces->modules.end() ? std::string{} : found->second.unit;
    };
    const bool local = m_localModules.contains(module);
    const auto file = local ? fileOf(module) : std::string{};
    const auto unit = local ? std::string{} : unitOf(module);
    if (local) {
        const auto here = fileOf(m_currentModulePath);
        if (file.empty() || here.empty() || file == here) {
            return true;
        }
    } else if (!m_importedInterfaces) {
        return true;
    } else if (const auto found = m_importedInterfaces->modules.find(module);
               found == m_importedInterfaces->modules.end() || found->second.automaticImport) {
        return true;
    }
    const auto reaches = [&](const ImportSelection& import) {
        return module == import.module || module.starts_with(import.module + ".") ||
               (!file.empty() && fileOf(import.module) == file) ||
               (!unit.empty() && unitOf(import.module) == unit);
    };
    return std::ranges::any_of(m_declarationImports, reaches) ||
           std::ranges::any_of(m_importScopeStack, [&](const auto& scope) {
               return std::ranges::any_of(scope, reaches);
           });
}

auto TypeChecker::shortTypeNameReaches(const std::string& type) const -> bool {
    if (m_programRecords.contains(type) || !m_importedInterfaces) {
        return true;
    }
    if (m_importedInterfaces->modules.contains(type)) {
        return shortNameReaches(type);
    }
    return shortNameReaches(kex::mangle::scopeOf(type));
}

// Declared under the bare name itself: this program's, or a type at the top
// level of an imported file.
auto TypeChecker::bareTypeDeclared(const std::string& name) const -> bool {
    return m_declaredTypeNames.count(name) || m_recordFields.count(name) ||
           m_adtVariants.count(name) || aliasNamed(name) || m_distinctTypes.count(name) ||
           m_traits.lookup(name);
}

auto TypeChecker::unreachedImportedTypes(const std::string& name) const
    -> std::vector<std::string> {
    if (!m_importedInterfaces || !m_importedInterfaces->typeNames.contains(name) ||
        bareTypeDeclared(name)) {
        return {};
    }
    const auto suffix = "." + name;
    std::vector<std::string> candidates;
    for (const auto& type : m_importedInterfaces->typeNames) {
        if (!type.ends_with(suffix)) {
            continue;
        }
        if (shortTypeNameReaches(type)) {
            return {};
        }
        candidates.push_back(type);
    }
    std::sort(candidates.begin(), candidates.end());
    return candidates;
}

// Resolves a bare module segment against the modules `using` brought into
// scope, when `name` is not itself a registered module — `Set.from([…])`
// after `using Data.Set` writes the receiver as `Set`, but the module is
// registered as `Data.Set` (a file-level `module Data` header qualifies the
// nested `module Set do … end` constructor block that provides it).
//
// Precedence, most to least specific:
//   1. `name` is already a real key — never touched (this is what keeps
//      `Units.Data` and `Data.Set` unambiguous when a file imports both:
//      a literal `Data.Set.from(…)` matches this tier before any alias is
//      considered, so the `Data` → `Units.Data` alias below never gets a
//      chance to capture it).
//   2. An active `using M` whose last segment is `name` (`using Data.Set`
//      aliases bare `Set`), or whose immediate child `M.name` is a real
//      module (`using Net.HTTP` aliases bare `Status` to `Net.HTTP.Status`).
//      Two imports aliasing the same bare segment is an ambiguity — leave
//      `name` unresolved rather than guessing.
//   3. A unique module whose last segment is `name`, among those a short name
//      reaches (moduleNameReaches: the prelude's, and those a `using` in force
//      here loaded),
//      the same last resort `resolveRecordName` takes for record names. This
//      is what lets `UnorderedSet.from(…)` work from the same `using
//      Data.Set` that only aliases `Set` under rule 2, since `Data.Set` and
//      `Data.UnorderedSet` share a file but not a parent/child relationship.
//      With no `using` loading it, neither runtime has the module: the walker
//      said `undefined function: UnorderedSet.from`, BEAM `undef`.
auto TypeChecker::resolveModulePath(const std::string& name, const std::string& member) const
    -> std::string {
    auto resolved = resolveImportedModulePath(name, member);
    const auto exportsMember = [&](const std::string& module) {
        if (m_localModules.contains(module) &&
            m_userSignatures.contains(kex::mangle::qualify(module, member))) {
            return true;
        }
        // A constructor too: `Signal.Red =>` inside `module Lights`, beside
        // its `module Signal`, is `Lights.Signal.Red`.
        if (const auto constructors = m_moduleConstructors.find(module);
            m_localModules.contains(module) && constructors != m_moduleConstructors.end() &&
            constructors->second.contains(member)) {
            return true;
        }
        if (!m_importedInterfaces) {
            return false;
        }
        auto found = m_importedInterfaces->modules.find(module);
        if (found == m_importedInterfaces->modules.end()) {
            return false;
        }
        auto exported = found->second.exports.find(member);
        return exported != found->second.exports.end() && !exported->second.empty();
    };
    // A module of the enclosing module's own comes before another module the
    // name would otherwise reach: `Clock.now()` inside `module Clocks`,
    // beside its own `capability Clock`, called the prelude's `Time.Clock`
    // and failed on BEAM with `undef`, while the walker (which looks in the
    // module first) was right. The same holds where the name reaches no
    // module with the member at all: `Router.status` inside `module Http` is
    // `Http.Router.status`.
    if (auto nested = resolve_core::resolveInScopes(
            m_currentModulePath, name, [&](const std::string& candidate) {
                return candidate != resolved && m_localModules.contains(candidate) &&
                       moduleNameReaches(candidate) && exportsMember(candidate);
            })) {
        return *nested;
    }
    return resolved;
}

auto TypeChecker::sameNameModuleFitting(
    const std::string& written, const std::string& resolved, const ast::DotCall& call) const
    -> std::optional<std::string> {
    // The module's signatures for the function, from this unit or an
    // imported one.
    const auto signaturesOf = [&](const std::string& module) {
        std::vector<const Signature*> found;
        if (const auto own = m_userSignatures.find(kex::mangle::qualify(module, call.name));
            own != m_userSignatures.end() && m_localModules.contains(module)) {
            for (const auto& signature : own->second) {
                found.push_back(&signature);
            }
        }
        if (m_importedInterfaces) {
            for (const auto& key : {module, names::moduleAtom(module)}) {
                const auto interface = m_importedInterfaces->modules.find(key);
                if (interface == m_importedInterfaces->modules.end()) {
                    continue;
                }
                const auto exported = interface->second.exports.find(call.name);
                if (exported == interface->second.exports.end()) {
                    continue;
                }
                for (const auto& function : exported->second) {
                    found.push_back(&function.signature);
                }
            }
        }
        return found;
    };
    // Whether one of them takes the call: as many arguments as it has
    // parameters, at least as many as it requires, and a parameter for each
    // label.
    const auto given = call.args.size() + call.namedArgs.size() + (call.block ? 1 : 0);
    const auto fits = [&](const std::string& module) {
        for (const auto* signature : signaturesOf(module)) {
            const auto required = signature->requiredParams.value_or(signature->params.size());
            if (given > signature->params.size() || given < required) {
                continue;
            }
            const bool labelled =
                std::all_of(call.namedArgs.begin(), call.namedArgs.end(), [&](const auto& named) {
                    return std::find(
                               signature->paramNames.begin(), signature->paramNames.end(),
                               named.first) != signature->paramNames.end();
                });
            if (labelled) {
                return true;
            }
        }
        return false;
    };
    auto others = sameNameModules(written, resolved);
    std::erase_if(others, [&](const std::string& other) { return signaturesOf(other).empty(); });
    if (others.empty()) {
        return std::nullopt;
    }
    if (fits(resolved)) {
        return resolved;
    }
    for (const auto& other : others) {
        if (fits(other)) {
            return other;
        }
    }
    return resolved;
}

auto TypeChecker::sameNameModules(const std::string& written, const std::string& resolved) const
    -> std::vector<std::string> {
    // The others the name reaches: a `using`'s module's child of that name.
    std::vector<std::string> others;
    const auto consider = [&](const ImportSelection& import) {
        if (import.alias) {
            return;
        }
        const auto root = written.substr(0, written.find('.'));
        const bool included = import.onlyNames.empty() ||
                              std::find(import.onlyNames.begin(), import.onlyNames.end(), root) !=
                                  import.onlyNames.end();
        const bool excluded =
            std::find(import.exceptNames.begin(), import.exceptNames.end(), root) !=
            import.exceptNames.end();
        const auto child = import.module + "." + written;
        if (included && !excluded && child != resolved &&
            std::find(others.begin(), others.end(), child) == others.end()) {
            others.push_back(child);
        }
    };
    for (const auto& import : m_declarationImports) {
        consider(import);
    }
    for (const auto& scope : m_importScopeStack) {
        for (const auto& import : scope) {
            consider(import);
        }
    }
    if (written != resolved && std::find(others.begin(), others.end(), written) == others.end()) {
        others.push_back(written);
    }
    return others;
}

auto TypeChecker::resolveImportedModulePath(
    const std::string& name, const std::string& member) const -> std::string {
    // A `make X<A> do ... end` block unconditionally creates a placeholder
    // `ifaces.modules[typeName]` entry while scanning its own functions
    // (`prelude_interfaces.hxx`'s `collectMakeMember`), keyed by the type's
    // BARE written name regardless of the file's enclosing `module` header —
    // so `ifaces.modules["Set"]` exists even though `Set`'s static
    // constructors (`from`, `empty`) were published under the qualified
    // `Data.Set`. A mere key match is therefore not enough to trust `name`
    // literally; the literal module must actually export `member`.
    auto exportsMember = [&](const std::string& module) {
        if (m_localModules.contains(module) &&
            m_userSignatures.contains(kex::mangle::qualify(module, member))) {
            return true;
        }
        if (!m_importedInterfaces) {
            return false;
        }
        auto found = m_importedInterfaces->modules.find(module);
        if (found == m_importedInterfaces->modules.end()) {
            return false;
        }
        auto exported = found->second.exports.find(member);
        return exported != found->second.exports.end() && !exported->second.empty();
    };
    const auto canonicalModule = [&](const std::string& module) {
        if (exportsMember(module)) {
            return module;
        }
        const auto backend = names::moduleAtom(module);
        return exportsMember(backend) ? backend : module;
    };
    if (exportsMember(canonicalModule(name))) {
        return canonicalModule(name);
    }
    // `using M, as: A` binds `A` (and `A.Child`) to `M`. Innermost scope
    // first, so a block-level alias shadows a file-level one.
    auto aliased = [&](const ImportSelection& import) -> std::optional<std::string> {
        if (!import.alias) {
            return std::nullopt;
        }
        const auto& alias = *import.alias;
        if (name != alias && !name.starts_with(alias + ".")) {
            return std::nullopt;
        }
        const auto target = canonicalModule(import.module + name.substr(alias.size()));
        return exportsMember(target) ? std::optional<std::string>{target} : std::nullopt;
    };
    for (auto scope = m_importScopeStack.rbegin(); scope != m_importScopeStack.rend(); ++scope) {
        for (const auto& import : *scope) {
            if (auto target = aliased(import)) {
                return *target;
            }
        }
    }
    for (const auto& import : m_declarationImports) {
        if (auto target = aliased(import)) {
            return *target;
        }
    }
    auto lastSegmentOf = [](const std::string& module) {
        const auto dot = module.rfind('.');
        return dot == std::string::npos ? module : module.substr(dot + 1);
    };
    auto consider = [&](const ImportSelection& import, std::vector<std::string>& candidates) {
        if (import.alias) {
            return;
        }
        const auto& module = import.module;
        const auto child = module + "." + name;
        const auto root = name.substr(0, name.find('.'));
        const bool included = import.onlyNames.empty() ||
                              std::find(import.onlyNames.begin(), import.onlyNames.end(), root) !=
                                  import.onlyNames.end();
        const bool excluded =
            std::find(import.exceptNames.begin(), import.exceptNames.end(), root) !=
            import.exceptNames.end();
        if (included && !excluded && exportsMember(canonicalModule(child))) {
            candidates.push_back(canonicalModule(child));
            return;
        }
        if (lastSegmentOf(module) == name && exportsMember(canonicalModule(module))) {
            candidates.push_back(canonicalModule(module));
        }
    };
    std::vector<std::string> candidates;
    for (const auto& import : m_declarationImports) {
        consider(import, candidates);
    }
    for (const auto& scope : m_importScopeStack) {
        for (const auto& import : scope) {
            consider(import, candidates);
        }
    }
    std::sort(candidates.begin(), candidates.end());
    candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());
    if (candidates.size() == 1) {
        return candidates.front();
    }
    if (!candidates.empty()) {
        return name;
    }

    if (!m_importedInterfaces) {
        return name;
    }
    std::optional<std::string> unique;
    const auto suffix = "." + name;
    for (const auto& [candidate, _] : m_importedInterfaces->modules) {
        if (candidate.size() <= suffix.size() ||
            candidate.compare(candidate.size() - suffix.size(), suffix.size(), suffix) != 0 ||
            !exportsMember(candidate) || !moduleNameReaches(candidate)) {
            continue;
        }
        if (unique && *unique != candidate) {
            return name;
        }
        unique = candidate;
    }
    return unique.value_or(name);
}

// `Just`, `None`, `Ok` and `Error` are what the language itself builds and
// matches: `T?` is `Optional<T>`, `or!` a `Result`, `.try` and `if @x` unwrap
// them. A program's own type declaring one took it over in that file, so
// `None` became `Answer.None` and an `Optional` given `None` failed far from
// the declaration. The prelude's two types are the imported ones; the stdlib
// module that declares one imports no such type, so it is not refused.
auto TypeChecker::reportReservedConstructor(
    const ast::TypeDef& def, const std::string& name, const SourceLocation& at) -> void {
    if (!m_importedInterfaces) {
        return;
    }
    for (const auto& adt : m_importedInterfaces->adts) {
        if (adt.name != kex::names::kOptionalType && adt.name != kex::names::kResultType) {
            continue;
        }
        if (std::find(adt.constructors.begin(), adt.constructors.end(), name) !=
            adt.constructors.end()) {
            error(
                diag::Code::ReservedPreludeConstructor, at,
                {{"name", name}, {"type", adt.name}, {"owner", def.name}});
            return;
        }
    }
}

auto TypeChecker::registerAdt(const ast::TypeDef& def, const std::string& modulePath) -> void {
    if (!def.variants) {
        return;
    }

    if (def.isDistinct || kex::isTransparentTypeAlias(def)) {
        return;
    }

    std::vector<std::string> names;
    std::unordered_set<std::string> nullary;
    for (const auto& variant : *def.variants) {
        auto name = extractConstructorName(variant);
        if (!name) {
            return; // not constructor-shaped — a type alias, skip entirely
        }
        reportReservedConstructor(def, *name, variant->location);
        names.push_back(*name);
        if (std::holds_alternative<ast::TypeName>(variant->kind)) {
            nullary.insert(*name);
        }
        if (!modulePath.empty()) {
            continue;
        }
        if (std::holds_alternative<ast::TypeName>(variant->kind)) {
            m_nullaryConstructors.insert(*name);
        }
        // Payload arity: `None` is 0, `Just(T)` is 1, `Between(A, B)` is 2.
        if (auto* gt = std::get_if<ast::GenericType>(&variant->kind)) {
            m_constructorArity[*name] = gt->args.size();
        } else {
            m_constructorArity[*name] = 0;
        }
    }
    if (names.empty()) {
        return;
    }

    // Inside a module the ADT's identity is qualified, like a record's. Its
    // constructors stay out of the bare-name owner map: `Kex.Backend`'s
    // `Beam` is reached through the module, never by spelling alone.
    const auto identity = modulePath.empty() ? def.name : modulePath + "." + def.name;
    if (modulePath.empty() && m_preludeShadows.contains(def.name)) {
        m_shadowingConstructors.insert(names.begin(), names.end());
    }
    m_adtVariants[identity] = names;
    m_adtDeclarations[identity] = def.location;
    m_nullaryVariants[identity] = std::move(nullary);
    m_declaredTypeArity[identity] = def.typeParams.size();
    if (modulePath.empty()) {
        for (const auto& name : names) {
            m_adtOfConstructor[name] = def.name;
        }
    }

    // Record what each constructor produces, so `Just(1)` infers as an
    // Optional instead of `unknown` — without that, a mismatched pattern in
    // `if let Ok(x) = Just(1)` has no scrutinee type to be checked against.
    for (const auto& variant : *def.variants) {
        auto name = extractConstructorName(variant);
        if (!name) {
            continue;
        }
        ConstructorResult result;
        result.adtName = identity;
        result.typeParamCount = def.typeParams.size();
        result.typeParams = def.typeParams;
        if (const auto* generic = std::get_if<ast::GenericType>(&variant->kind)) {
            for (const auto& payload : generic->args) {
                int slot = -1;
                if (payload) {
                    if (const auto* named = std::get_if<ast::TypeName>(&payload->kind);
                        named && named->parts.size() == 1) {
                        auto found = std::find(
                            def.typeParams.begin(), def.typeParams.end(), named->parts.front());
                        if (found != def.typeParams.end()) {
                            slot = static_cast<int>(found - def.typeParams.begin());
                        }
                    } else if (const auto* var = std::get_if<ast::GenericVar>(&payload->kind)) {
                        auto found =
                            std::find(def.typeParams.begin(), def.typeParams.end(), var->name);
                        if (found != def.typeParams.end()) {
                            slot = static_cast<int>(found - def.typeParams.begin());
                        }
                    }
                }
                result.slots.push_back(slot);
                // Keep the declared type too, so a pattern binding can take
                // its type from the declaration rather than waiting for a use
                // to constrain it. Resolved once every declaration is
                // registered (settleConstructorPayloads).
                result.payloadTypes.push_back(nullptr);
                result.payloadExprs.push_back(payload.get());
            }
        }
        result.modulePath = modulePath;
        if (const auto imports = m_typeImports.find(&def); imports != m_typeImports.end()) {
            result.imports = imports->second;
        }
        result.declaredHere = true;
        const auto key = modulePath.empty() ? *name : kex::mangle::qualify(modulePath, *name);
        m_constructorResult[key] = std::move(result);
        m_declaredConstructors.push_back(key);
    }
}

// A nullary constructor is typed as its own singleton type (`Less`, and the
// typestate modes `Read`/`Write` that `FS.File.open` is overloaded on), so two
// branches returning different constructors of one ADT — `c then Less else
// Greater` — are not a mismatch but that ADT. Null when `a` and `b` are not
// two distinct constructors of the same ADT (an ADT meeting one of its own
// constructors already passes argMatchesParam).
auto TypeChecker::siblingConstructorJoin(const TypePtr& a, const TypePtr& b) const -> TypePtr {
    const auto left = resolve(a);
    const auto right = resolve(b);
    // Where the two differ only by sibling variants, inside a tuple, list or
    // optional as well: `[(Name, "a"), (Title, "b")]` is a list of
    // `(Detail, String)`. Parts that are the same type stay as they are.
    const auto part = [&](const TypePtr& x, const TypePtr& y) -> TypePtr {
        if (typesEqual(x, y)) {
            return x;
        }
        return siblingConstructorJoin(x, y);
    };
    if (const auto* l = std::get_if<TupleType>(&left->kind)) {
        if (const auto* r = std::get_if<TupleType>(&right->kind);
            r && l->elements.size() == r->elements.size()) {
            std::vector<TypePtr> elements;
            for (std::size_t i = 0; i < l->elements.size(); ++i) {
                auto joined = part(l->elements[i], r->elements[i]);
                if (!joined) {
                    return nullptr;
                }
                elements.push_back(std::move(joined));
            }
            return Type::tuple(std::move(elements));
        }
    }
    if (const auto* l = std::get_if<ListType>(&left->kind)) {
        if (const auto* r = std::get_if<ListType>(&right->kind)) {
            if (auto joined = part(l->element, r->element)) {
                return Type::list(std::move(joined));
            }
        }
    }
    if (const auto* l = std::get_if<OptionalType>(&left->kind)) {
        if (const auto* r = std::get_if<OptionalType>(&right->kind)) {
            if (auto joined = part(l->inner, r->inner)) {
                return Type::optional(std::move(joined));
            }
        }
    }
    const auto* leftNamed = std::get_if<NamedType>(&left->kind);
    const auto* rightNamed = std::get_if<NamedType>(&right->kind);
    if (!leftNamed || !rightNamed || !leftNamed->typeArgs.empty() ||
        !rightNamed->typeArgs.empty()) {
        return nullptr;
    }
    const auto* leftOwner = constructorOwner(*leftNamed);
    const auto* rightOwner = constructorOwner(*rightNamed);
    if (!leftOwner || !rightOwner || *leftOwner != *rightOwner) {
        return nullptr;
    }
    return Type::named(*leftOwner);
}

auto TypeChecker::scopedConstructorOwner(const std::string& name) const -> const ConstructorOwner* {
    // A spelling with one owner is already in m_adtOfConstructor.
    if (m_adtOfConstructor.count(name)) {
        return nullptr;
    }
    const auto owners = m_constructorOwners.find(name);
    if (owners == m_constructorOwners.end()) {
        return nullptr;
    }
    auto visible = [&](const std::string& adt) {
        const auto dot = adt.rfind('.');
        // A top-level stdlib ADT is file-level prelude: always in scope.
        if (dot == std::string::npos) {
            return true;
        }
        const auto module = adt.substr(0, dot);
        if (m_currentModulePath == module || m_currentModulePath.starts_with(module + ".")) {
            return true;
        }
        if (topLevelTypeScoped(module, adt)) {
            return false;
        }
        if (moduleMemberImported(module, name)) {
            return true;
        }
        if (!m_importedInterfaces) {
            return false;
        }
        const auto imported = m_importedInterfaces->modules.find(module);
        return imported != m_importedInterfaces->modules.end() && imported->second.automaticImport;
    };
    const ConstructorOwner* chosen = nullptr;
    for (const auto& owner : owners->second) {
        if (!visible(owner.adt)) {
            continue;
        }
        if (chosen && chosen->adt != owner.adt) {
            return nullptr;
        }
        chosen = &owner;
    }
    return chosen;
}

auto TypeChecker::constructorOwner(const NamedType& named) const -> const std::string* {
    if (!named.typeArgs.empty()) {
        return nullptr;
    }
    if (!named.variant.empty()) {
        return &named.name;
    }
    auto owner = m_adtOfConstructor.find(named.name);
    if (owner == m_adtOfConstructor.end()) {
        // A constructor of a module's ADT — `Twomod.Access`'s `Private` — is
        // owned only where that module is in scope. Without it, `Private`
        // and `Public` did not join in a `then … else` (kexhq/kex#504) and
        // `Type.of(Public)` was not widened to its type (#505).
        if (const auto* scoped = scopedConstructorOwner(named.name)) {
            return &scoped->adt;
        }
        const std::string* found = nullptr;
        for (const auto& [module, constructors] : m_moduleConstructors) {
            const auto constructor = constructors.find(named.name);
            if (constructor == constructors.end() || constructor->second.typeName.empty()) {
                continue;
            }
            if (!withinModule(module) && !moduleMemberImported(module, named.name)) {
                continue;
            }
            if (found && *found != constructor->second.typeName) {
                return nullptr;
            }
            found = &constructor->second.typeName;
        }
        return found;
    }
    // `Kex.Backend` is registered as the ADT `Backend`, and `Backend` is also
    // a nullary NetErrorKind constructor. Looked up by spelling alone, every
    // `Backend` value became a NetErrorKind.
    if (owner->second != named.name &&
        (m_adtVariants.count(named.name) || m_typeAliases.count(named.name) ||
         isPrimitiveTypeName(named.name))) {
        return nullptr;
    }
    return &owner->second;
}

auto TypeChecker::constructorInfo(const std::string& name, const std::string& scope) const
    -> const ConstructorResult* {
    auto found = scope.empty() ? m_constructorResult.end()
                               : m_constructorResult.find(kex::mangle::qualify(scope, name));
    if (!scope.empty()) {
        return found == m_constructorResult.end() ? nullptr : &found->second;
    }
    // A constructor declared in this lexical module shadows an imported
    // constructor with the same spelling (for example a local Done versus
    // Control.Retry's Done). Do not let stdlib interfaces choose its ADT.
    for (auto module = scope.empty() ? m_currentModulePath : std::string{}; !module.empty();) {
        found = m_constructorResult.find(kex::mangle::qualify(module, name));
        if (found != m_constructorResult.end()) {
            break;
        }
        const auto dot = module.rfind('.');
        if (dot == std::string::npos) {
            break;
        }
        module.resize(dot);
    }
    if (found == m_constructorResult.end()) {
        found = m_constructorResult.find(name);
    }
    // A constructor of a module of this program that a `using` brings in
    // bare (`WantStore(pid)` under `using Store`), where one module does.
    if (found == m_constructorResult.end() && !name.empty() && kex::startsUppercase(name)) {
        for (const auto& [module, constructors] : m_moduleConstructors) {
            if (!constructors.count(name) || !moduleMemberImported(module, name, true)) {
                continue;
            }
            const auto imported = m_constructorResult.find(kex::mangle::qualify(module, name));
            if (imported == m_constructorResult.end()) {
                continue;
            }
            if (found != m_constructorResult.end()) {
                return nullptr;
            }
            found = imported;
        }
    }
    return found == m_constructorResult.end() ? nullptr : &found->second;
}

auto TypeChecker::constructorOf(const std::string& adt, const std::string& name) const
    -> const ConstructorResult* {
    const auto declaredBy = [&](const std::string& key) -> const ConstructorResult* {
        const auto found = m_constructorResult.find(key);
        return found != m_constructorResult.end() && found->second.adtName == adt ? &found->second
                                                                                  : nullptr;
    };
    if (const auto* topLevel = declaredBy(name)) {
        return topLevel;
    }
    for (const auto& [module, constructors] : m_moduleConstructors) {
        if (const auto constructor = constructors.find(name);
            constructor != constructors.end() && constructor->second.typeName == adt) {
            if (const auto* member = declaredBy(kex::mangle::qualify(module, name))) {
                return member;
            }
        }
    }
    return nullptr;
}

// What each constructor holds, now that every type is known. Read as the sum
// type was registered, `Opened(Info)` did not know its own module's `Info`
// yet, and took the arity of Control.Retry's (`Info` "takes 1 type argument").
auto TypeChecker::settleConstructorPayloads() -> void {
    for (const auto& key : m_declaredConstructors) {
        auto& info = m_constructorResult.at(key);
        for (std::size_t i = 0; i < info.payloadTypes.size(); ++i) {
            info.payloadTypes[i] = declaredPayload(info, i);
        }
    }
    for (auto& [_, info] : m_constructorResult) {
        if (!info.declaredHere) {
            for (auto& payload : info.payloadTypes) {
                payload = expandTypeAliases(payload);
            }
        }
    }
}

auto TypeChecker::declaredPayload(const ConstructorResult& info, std::size_t i) -> TypePtr {
    auto payload = i < info.payloadTypes.size() ? info.payloadTypes[i] : nullptr;
    if (i >= info.payloadExprs.size() || !info.payloadExprs[i]) {
        return payload;
    }
    // Written where the type is declared, whoever asks: not with the `using`s
    // of the function being checked.
    const auto previousModule = std::exchange(m_currentModulePath, info.modulePath);
    auto previousImports = std::exchange(m_declarationImports, info.imports);
    auto previousScopes = std::exchange(m_importScopeStack, {});
    std::unordered_map<std::string, TypePtr> generics;
    for (std::size_t p = 0; p < info.typeParams.size(); ++p) {
        generics.emplace(info.typeParams[p], Type::genericLetter(-static_cast<int>(p + 1)));
    }
    auto resolved = resolveTypeExpr(*info.payloadExprs[i], generics);
    m_currentModulePath = previousModule;
    m_declarationImports = std::move(previousImports);
    m_importScopeStack = std::move(previousScopes);
    if (resolved && !std::holds_alternative<UnknownType>(resolved->kind)) {
        return resolved;
    }
    return payload;
}

auto TypeChecker::checkConstructorPayloads(
    const std::string& name,
    const std::vector<TypePtr>& argTypes,
    const WrittenArgs& written,
    SourceLocation loc,
    const std::string& scope) -> void {
    const auto* info = constructorInfo(name, scope);
    if (!info) {
        return;
    }
    // How many values, wherever the constructor is declared: `Just()` was
    // accepted, and failed on BEAM with a pattern mismatch.
    std::optional<size_t> declaredArity;
    if (info->declaredHere) {
        declaredArity = info->payloadTypes.size();
    } else if (!info->modulePath.empty()) {
        if (const auto module = m_moduleConstructors.find(info->modulePath);
            module != m_moduleConstructors.end()) {
            if (const auto found = module->second.find(name); found != module->second.end()) {
                declaredArity = found->second.arity;
            }
        }
    } else if (const auto found = m_constructorArity.find(name);
               found != m_constructorArity.end()) {
        declaredArity = found->second;
    }
    if (!declaredArity) {
        return;
    }
    const auto arity = *declaredArity;
    // A spelling two imported types share (FS's and FileHandle's
    // `InvalidUtf8`) may have been looked up as the other one: any of them
    // taking this many values answers.
    const auto anySameNamedTakes = [&](std::size_t given) {
        if (info->declaredHere) {
            return false;
        }
        if (const auto bare = m_constructorArity.find(name);
            bare != m_constructorArity.end() && bare->second == given) {
            return true;
        }
        return std::any_of(
            m_moduleConstructors.begin(), m_moduleConstructors.end(), [&](const auto& module) {
                const auto found = module.second.find(name);
                return found != module.second.end() && found->second.arity == given;
            });
    };
    if (argTypes.size() != arity && !anySameNamedTakes(argTypes.size())) {
        if (arity == 1) {
            error(
                diag::Code::ConstructorArityOne, loc,
                {{"name", name}, {"given", std::to_string(argTypes.size())}});
        } else {
            error(
                diag::Code::ConstructorArity, loc,
                {{"name", name},
                 {"count", std::to_string(arity)},
                 {"given", std::to_string(argTypes.size())}});
        }
        return;
    }
    // Taken as another type's constructor of this spelling, whose payloads
    // these are not.
    if (argTypes.size() != arity) {
        return;
    }
    // Each value against the payload as declared, where both are known:
    // a payload that is one of the type's parameters (`Just(A)`) takes any.
    for (std::size_t i = 0; i < arity; ++i) {
        if (i < info->slots.size() && info->slots[i] >= 0) {
            continue;
        }
        const auto declared = declaredPayload(*info, i);
        if (!declared || !argTypes[i]) {
            continue;
        }
        const auto expected = resolve(declared);
        const auto actual = resolve(argTypes[i]);
        const auto* value = written.size() == argTypes.size() ? written[i] : nullptr;
        if (value) {
            settleLiterals(*value, expected);
        }
        if (isUndetermined(expected) || isUndetermined(actual) ||
            argMatchesParam(actual, expected) || (value && literalCoercesTo(*value, expected))) {
            continue;
        }
        // Once, however often the call is inferred.
        const auto code =
            arity == 1 ? diag::Code::ConstructorValueType : diag::Code::ConstructorValueTypeAt;
        diag::Args args = {
            {"name", name}, {"expected", typeToString(expected)}, {"actual", typeToString(actual)}};
        if (arity != 1) {
            args.emplace_back("index", std::to_string(i + 1));
        }
        const auto key = std::string(loc.file) + ':' + std::to_string(loc.line) + ':' +
                         std::to_string(loc.column) + ':' + diag::render(code, args);
        if (m_reportedOnce.insert(key).second) {
            error(code, loc, std::move(args));
        }
    }
}

auto TypeChecker::constructorResultType(
    const std::string& name, const std::vector<TypePtr>& argTypes, const std::string& scope)
    -> TypePtr {
    const auto* found = constructorInfo(name, scope);
    if (!scope.empty() && !found) {
        return nullptr;
    }
    // A spelling constructors of several arities share (the prelude's
    // `WriteFailed(reason)` and FS's `WriteFailed(path, reason)`): the one
    // found by name alone, but taking another number of values, is not the
    // one meant. Left to the imported-constructor lookup, which matches the
    // count. One this program declares is always the one meant: a local
    // `Done(String)` called as `Done()` went to the prelude's nullary
    // `Done` and was never held to its one value.
    if (found && scope.empty() && found->payloadTypes.size() != argTypes.size() &&
        spellingHasSeveralArities(name) && !m_shadowingConstructors.contains(name) &&
        !found->declaredHere) {
        return nullptr;
    }
    if (!found) {
        // A payload constructor whose spelling two ADTs share (`Text(s)`):
        // its ADT is the one in scope.
        if (const auto* owner = scopedConstructorOwner(name);
            owner && owner->arity > 0 && owner->arity == argTypes.size() && !owner->generic) {
            return Type::named(owner->adt);
        }
        return nullptr;
    }
    const auto& info = *found;
    // The program's own constructor builds its own type, also when the
    // prelude has a type of that name.
    const bool own = scope.empty() && m_shadowingConstructors.contains(name);

    std::vector<TypePtr> typeArgs;
    typeArgs.reserve(info.typeParamCount);
    for (size_t i = 0; i < info.typeParamCount; ++i) {
        typeArgs.push_back(freshTypeVar());
    }
    std::unordered_set<int> filled;
    for (std::size_t i = 0; i < info.slots.size() && i < argTypes.size(); ++i) {
        const auto slot = info.slots[i];
        if (slot >= 0 && static_cast<std::size_t>(slot) < typeArgs.size() && argTypes[i]) {
            // Two payloads of one parameter (`Both(T, T)`) join, as a list's
            // elements do; the last one's type used to stand for both
            // (kexhq/kex#1405).
            typeArgs[slot] = filled.insert(slot).second
                                 ? argTypes[i]
                                 : joinBranchType(typeArgs[slot], argTypes[i]);
        }
    }
    // A parameter inside a payload (`Node(T, [T])`) is filled as a record
    // field's is.
    std::unordered_map<int, TypePtr> nested;
    for (std::size_t i = 0; i < info.payloadTypes.size() && i < argTypes.size(); ++i) {
        if ((i < info.slots.size() && info.slots[i] >= 0) || typeArgs.empty() || !argTypes[i]) {
            continue;
        }
        bindRecordTypeParams(
            declaredPayload(info, i), resolvedThroughout(argTypes[i]), nested,
            [&](const TypePtr& held, const TypePtr& next) { return joinBranchType(held, next); });
    }
    for (const auto& [letter, type] : nested) {
        const auto slot = -letter - 1;
        if (slot >= 0 && static_cast<std::size_t>(slot) < typeArgs.size()) {
            typeArgs[slot] = filled.contains(slot) ? joinBranchType(typeArgs[slot], type) : type;
        }
    }

    // `X?` is its own type kind everywhere else in the checker, so the
    // prelude's Optional has to produce that rather than a NamedType.
    if (info.adtName == kex::names::kOptionalType) {
        return Type::optional(typeArgs.empty() ? Type::unknown() : typeArgs[0]);
    }
    auto result = Type::named(info.adtName, std::move(typeArgs));
    return own ? ownType(result) : result;
}

auto TypeChecker::registerAdtsInModule(const ast::ModuleDef& mod) -> void {
    const auto previousModule = m_currentModulePath;
    m_currentModulePath = previousModule.empty() || mod.name.starts_with(previousModule + ".")
                              ? mod.name
                              : previousModule + "." + mod.name;
    for (const auto& item : mod.body) {
        std::visit(
            [this, &mod](const auto& node) {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, std::unique_ptr<ast::TypeDef>>) {
                    if (!node) {
                        return;
                    }
                    registerAdt(*node, m_currentModulePath);
                    if (auto constructors = kex::typeConstructors(*node)) {
                        for (const auto& constructor : *constructors) {
                            m_moduleConstructors[mod.name][constructor.name] = {
                                m_currentModulePath + "." + node->name, constructor.arity, true};
                        }
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::ModuleDef>>) {
                    if (node) {
                        registerAdtsInModule(*node);
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::VisibilityBlock>>) {
                    if (!node) {
                        return;
                    }
                    for (const auto& visible : node->items) {
                        if (const auto* type = std::get_if<std::unique_ptr<ast::TypeDef>>(&visible);
                            type && *type) {
                            registerAdt(**type, m_currentModulePath);
                            if (auto constructors = kex::typeConstructors(**type)) {
                                for (const auto& constructor : *constructors) {
                                    m_moduleConstructors[mod.name][constructor.name] = {
                                        m_currentModulePath + "." + (*type)->name,
                                        constructor.arity, node->isPublic};
                                }
                            }
                        }
                    }
                }
            },
            item);
    }
    m_currentModulePath = previousModule;
}

auto TypeChecker::typeDefToType(const ast::TypeDef& def) -> TypePtr {
    if (!def.variants || def.variants->empty()) {
        return Type::unknown();
    }
    // A generic alias's parameters take the negative TypeVar slots -1, -2, …
    // — the convention `substituteInterfaceGenerics` fills — so an applied
    // alias (`Predicate<Integer>`) can be expanded by substituting its
    // arguments, the way a distinct type's backing type already is (#337).
    std::unordered_map<std::string, TypePtr> aliasParams;
    for (size_t i = 0; i < def.typeParams.size(); ++i) {
        aliasParams[def.typeParams[i]] = Type::genericLetter(-static_cast<int>(i + 1));
    }
    // The body names types the way its own module imported them — an alias
    // is expanded once, here, not re-read wherever it is used.
    struct RestoreImports {
        std::vector<ImportSelection>& target;
        std::vector<ImportSelection> saved;
        ~RestoreImports() {
            target = std::move(saved);
        }
    } restoreImports{m_declarationImports, m_declarationImports};
    if (auto imports = m_typeImports.find(&def); imports != m_typeImports.end()) {
        m_declarationImports = imports->second;
    }
    // Build variant types, then fold into a union if more than one.
    std::vector<TypePtr> parts;
    for (const auto& v : *def.variants) {
        if (v) {
            parts.push_back(resolveTypeExpr(*v, aliasParams));
        }
    }
    if (parts.empty()) {
        return Type::unknown();
    }
    if (parts.size() == 1) {
        return parts[0];
    }
    return std::make_shared<Type>(Type{UnionType{std::move(parts)}});
}

auto TypeChecker::resolveDistinctName(const std::string& name) const -> std::string {
    if (name.find('.') != std::string::npos && m_distinctTypes.count(name)) {
        return name;
    }
    auto scope = m_currentModulePath;
    while (!scope.empty()) {
        const auto candidate = scope + "." + name;
        if (m_distinctTypes.count(candidate)) {
            return candidate;
        }
        const auto dot = scope.rfind('.');
        if (dot == std::string::npos) {
            break;
        }
        scope.resize(dot);
    }
    return name;
}

// What a value of `type` is at run time: its backing, through every distinct
// type that wraps another.
auto TypeChecker::runtimeType(const TypePtr& type) const -> TypePtr {
    auto value = resolve(type);
    for (int depth = 0; depth < 8; ++depth) {
        const auto backing = distinctBacking(value);
        if (!backing || typesEqual(backing, value)) {
            break;
        }
        value = resolve(backing);
    }
    return value;
}

// How many arguments a value of the type takes when run: a tuple that is the
// only parameter is a parameter list.
static auto takenArguments(const FuncType& function) -> size_t {
    if (function.params.size() == 1 && function.params[0]) {
        if (const auto* list = std::get_if<TupleType>(&function.params[0]->kind);
            list && list->elements.size() > 1) {
            return list->elements.size();
        }
    }
    return function.params.size();
}

// Whether no test on a value tells the two types apart: `[Integer]` and
// `[String]` are both lists, `UserId` and the String behind it both strings.
// False where a type says nothing certain about its values (a union, a type
// variable).
auto TypeChecker::sameAtRunTime(const TypePtr& left, const TypePtr& right) const -> bool {
    const auto one = runtimeType(left);
    const auto other = runtimeType(right);
    // Every `Byte` is an Integer, and nothing on it says which was meant.
    const auto wholeNumber = [](const TypePtr& type) {
        const auto* primitive = std::get_if<PrimitiveType>(&type->kind);
        return std::holds_alternative<SizedIntType>(type->kind) ||
               (primitive && primitive->kind == PrimitiveType::Integer);
    };
    if (wholeNumber(one) && wholeNumber(other) && !typesEqual(one, other)) {
        return true;
    }
    return std::visit(
        [&](const auto& kind) {
            using T = std::decay_t<decltype(kind)>;
            const auto* same = std::get_if<T>(&other->kind);
            if constexpr (std::is_same_v<T, NamedType>) {
                return same && kind.name == same->name;
            } else if constexpr (std::is_same_v<T, TupleType>) {
                return same && kind.elements.size() == same->elements.size();
            } else if constexpr (
                std::is_same_v<T, ListType> || std::is_same_v<T, MapType> ||
                std::is_same_v<T, OptionalType>) {
                return same != nullptr;
            } else if constexpr (std::is_same_v<T, FuncType>) {
                return same && takenArguments(kind) == takenArguments(*same);
            } else if constexpr (std::is_same_v<T, PrimitiveType>) {
                return same && typesEqual(one, other);
            } else {
                return false;
            }
        },
        one->kind);
}

auto TypeChecker::indistinguishableMembers(const TypePtr& type) const
    -> std::optional<std::pair<TypePtr, TypePtr>> {
    const auto* members = type ? std::get_if<UnionType>(&resolve(type)->kind) : nullptr;
    if (!members) {
        return std::nullopt;
    }
    const auto distinct = [&](const TypePtr& member) {
        const auto backing = distinctBacking(resolve(member));
        return backing && !typesEqual(backing, resolve(member));
    };
    for (std::size_t i = 0; i < members->members.size(); ++i) {
        for (std::size_t j = i + 1; j < members->members.size(); ++j) {
            const auto& left = members->members[i];
            const auto& right = members->members[j];
            if ((distinct(left) || distinct(right)) &&
                typesEqual(runtimeType(left), runtimeType(right))) {
                return distinct(left) ? std::make_pair(left, right) : std::make_pair(right, left);
            }
        }
    }
    return std::nullopt;
}

auto TypeChecker::innermostDistinct(const TypePtr& type) const -> TypePtr {
    const auto value = resolve(type);
    if (const auto* list = std::get_if<ListType>(&value->kind)) {
        return innermostDistinct(list->element);
    }
    if (const auto* optional = std::get_if<OptionalType>(&value->kind)) {
        return innermostDistinct(optional->inner);
    }
    return value;
}

auto TypeChecker::distinctTraitClash(const TypePtr& arg, const TypePtr& param) const
    -> std::string {
    const auto value = resolve(arg);
    // Through a container both sides share: `[BookId]` held as `[Labeled]`.
    if (const auto* list = std::get_if<ListType>(&value->kind)) {
        if (const auto* wantedList = std::get_if<ListType>(&resolve(param)->kind)) {
            return distinctTraitClash(list->element, wantedList->element);
        }
    }
    if (const auto* optional = std::get_if<OptionalType>(&value->kind)) {
        if (const auto* wantedOptional = std::get_if<OptionalType>(&resolve(param)->kind)) {
            return distinctTraitClash(optional->inner, wantedOptional->inner);
        }
    }
    const auto* named = std::get_if<NamedType>(&value->kind);
    if (!named) {
        return {};
    }
    const auto backing = distinctBacking(value);
    if (!backing || typesEqual(backing, value)) {
        return {};
    }
    const auto wanted = resolve(param);
    std::string trait;
    if (const auto* bound = std::get_if<ConstrainedType>(&wanted->kind)) {
        trait = bound->traitName;
    } else if (const auto* traitNamed = std::get_if<NamedType>(&wanted->kind);
               traitNamed && m_traits.lookup(traitNamed->name)) {
        trait = traitNamed->name;
    }
    if (trait.empty() || !m_traits.implementsDirectly(named->name, trait)) {
        return {};
    }
    return trait;
}

auto TypeChecker::reportIndistinguishable(const TypePtr& type, SourceLocation location) -> void {
    if (const auto pair = indistinguishableMembers(type)) {
        const auto where = std::string(location.file) + ":" + std::to_string(location.line) + ":" +
                           std::to_string(location.column);
        if (!m_reportedIndistinguishable.insert(where).second) {
            return;
        }
        error(
            diag::Code::UnionMembersIndistinguishable, location,
            {{"left", typeToString(pair->first)}, {"right", typeToString(pair->second)}});
    }
}

auto TypeChecker::forEachRecordField(
    const std::function<void(const std::string&, const std::string&, const TypePtr&)>& visit) const
    -> void {
    for (const auto& [record, fields] : m_recordFields) {
        for (const auto& [field, type] : fields) {
            visit(record, field, type);
        }
    }
    if (!m_importedInterfaces) {
        return;
    }
    for (const auto& [record, fields] : m_importedInterfaces->recordFields) {
        if (m_recordFields.contains(record)) {
            continue;
        }
        for (const auto& [field, type] : fields) {
            visit(record, field, type);
        }
    }
}

auto TypeChecker::distinctIdentity(const TypePtr& type) const -> std::string {
    const auto* named = type ? std::get_if<NamedType>(&type->kind) : nullptr;
    if (!named) {
        return {};
    }
    if (m_distinctTypes.contains(named->name)) {
        return named->name;
    }
    auto resolved = resolveDistinctName(named->name);
    return m_distinctTypes.contains(resolved) ? resolved : std::string{};
}

auto TypeChecker::distinctBacking(const TypePtr& type) const -> TypePtr {
    if (!type) {
        return type;
    }
    const auto* named = std::get_if<NamedType>(&type->kind);
    if (!named) {
        return type;
    }
    auto found = m_distinctTypes.find(named->name);
    if (found == m_distinctTypes.end()) {
        const auto resolvedName = resolveDistinctName(named->name);
        found = m_distinctTypes.find(resolvedName);
    }
    if (found == m_distinctTypes.end() || !found->second.backingType) {
        return type;
    }

    std::unordered_map<int, TypePtr> substitutions;
    for (size_t i = 0; i < named->typeArgs.size(); ++i) {
        substitutions[-static_cast<int>(i + 1)] = named->typeArgs[i];
    }
    std::function<TypePtr(const TypePtr&)> substitute = [&](const TypePtr& part) -> TypePtr {
        if (!part) {
            return part;
        }
        if (const auto* var = std::get_if<TypeVar>(&part->kind)) {
            if (auto value = substitutions.find(var->id); value != substitutions.end()) {
                return value->second;
            }
            return part;
        }
        return mapTypeChildren(part, substitute);
    };
    auto backing = substitute(found->second.backingType);
    return distinctBacking(backing);
}

auto TypeChecker::representationsCompatible(const TypePtr& from, const TypePtr& to) -> bool {
    const auto source = distinctBacking(resolve(from));
    const auto target = distinctBacking(resolve(to));
    if (typesEqual(source, target)) {
        return true;
    }
    // A value the backing type already admits: `(2, -4)` is an
    // `(Integer, Integer)`, and `(Number, Number)` holds it. Only that way
    // round — a `Number` given back as an `Integer` might be a Float.
    const bool intoDistinct = !typesEqual(resolve(to), target);
    if (intoDistinct && argMatchesParam(source, target)) {
        return true;
    }
    return (m_traits.satisfies(source, "Integer") && m_traits.satisfies(target, "Integer")) ||
           (m_traits.satisfies(source, "Float") && m_traits.satisfies(target, "Float"));
}

// `check()` runs every FunctionDef before any make block (see its two-pass
// comment), so while a function body is being checked no LOCAL trait
// conformance has been registered yet — only imported ones and the builtins.
// A trait-typed default parameter value therefore had nothing to match
// against and was rejected (kexhq/kex#175). Registering the declared
// (type, trait) pairs up front fixes that; `checkTraitImplementation` still
// runs later and still reports a make block that fails to provide the
// trait's required functions.
// `capability Name do ... end` declares an interface AND its default
// implementation in one. The interface half is a trait synthesized from the
// module's own public functions, so `make Fake, implement: Name` works with
// the machinery that already exists, and the bodies remain the default the
// capability carries outside any `with` (kexhq/kex#143).
auto TypeChecker::registerCapabilityTraits(const ast::Program& program) -> void {
    std::function<void(const ast::ModuleDef&)> walk = [&](const ast::ModuleDef& module) {
        if (module.isCapability) {
            m_capabilities.insert(module.name);
            TraitDef td;
            td.name = module.name;
            for (const auto& mi : module.body) {
                std::visit(
                    [&](const auto& mn) {
                        using MT = std::decay_t<decltype(mn)>;
                        if constexpr (std::is_same_v<MT, std::unique_ptr<ast::FunctionDef>>) {
                            if (!mn || mn->clauses.empty()) {
                                return;
                            }
                            // A capability's INTERFACE is its `foul` members. A
                            // pure member performs no effect, so there is nothing
                            // for a stand-in to substitute and no reason to make
                            // one implement it — `IO.inspect` is deliberately pure
                            // (it is the debug hatch purity checking ignores) and
                            // requiring it would have kept `IO` from being a
                            // capability at all (kexhq/kex#143).
                            if (!mn->isFoul) {
                                return;
                            }
                            // What the member writes, read in its module, one
                            // requirement per overload (`take(text: String)`
                            // beside `take(count: Integer)`): an implementation
                            // in a stand-in (Net.Socket's Mock) takes its
                            // parameters from here, as one of a capability
                            // another unit declares does from its interface.
                            // Unwritten stays permissive.
                            const auto outerPath = std::exchange(m_currentModulePath, module.name);
                            std::size_t declarationsTaken = 0;
                            for (const auto* clausePtr : ast::signatureClauses(*mn)) {
                                const auto& clause = *clausePtr;
                                Signature sig;
                                sig.name = mn->name;
                                sig.isFoul = mn->isFoul;
                                const int varMark = m_nextTypeVar;
                                const bool writesTypes =
                                    clause.returnAnnotation ||
                                    std::any_of(
                                        clause.params.begin(), clause.params.end(),
                                        [](const ast::Param& p) { return p.type.has_value(); });
                                // Or a declaration of its name and arity
                                // (`connect : Endpoint -> Result<...>`), the
                                // next one not taken by an earlier overload.
                                bool declaredApart = false;
                                std::size_t seen = 0;
                                for (const auto& other : module.body) {
                                    if (writesTypes) {
                                        break;
                                    }
                                    const auto* ann =
                                        std::get_if<std::unique_ptr<ast::TypeAnnotation>>(&other);
                                    if (!ann || !*ann || (*ann)->name != mn->name) {
                                        continue;
                                    }
                                    auto declared = annotationToSignature(**ann, nullptr);
                                    if (!declared ||
                                        declared->params.size() != clause.params.size() ||
                                        seen++ < declarationsTaken) {
                                        continue;
                                    }
                                    sig.params = declared->params;
                                    sig.result = declared->result;
                                    declaredApart = true;
                                    ++declarationsTaken;
                                    break;
                                }
                                std::unordered_map<std::string, TypePtr> letters;
                                for (std::size_t i = 0; !declaredApart && i < clause.params.size();
                                     ++i) {
                                    const auto& param = clause.params[i];
                                    sig.params.push_back(
                                        param.type && *param.type
                                            ? resolveTypeExprNode(**param.type, letters)
                                            : Type::unknown());
                                }
                                if (!declaredApart) {
                                    sig.result = clause.returnAnnotation && *clause.returnAnnotation
                                                     ? resolveTypeExprNode(
                                                           **clause.returnAnnotation, letters)
                                                     : Type::unknown();
                                }
                                // Its letters are each implementation's own (`A` of
                                // `(TCPListener -> A) -> Result<A, NetError>`).
                                generalizeSignature(sig, varMark, nullptr, true);
                                td.requiredFunctions.push_back(std::move(sig));
                            }
                            m_currentModulePath = outerPath;
                        }
                    },
                    mi);
            }
            m_traits.define(std::move(td));
        }
        for (const auto& mi : module.body) {
            std::visit(
                [&](const auto& mn) {
                    using MT = std::decay_t<decltype(mn)>;
                    if constexpr (std::is_same_v<MT, std::unique_ptr<ast::ModuleDef>>) {
                        if (mn) {
                            walk(*mn);
                        }
                    }
                },
                mi);
        }
    };
    for (const auto& item : program.items) {
        std::visit(
            [&](const auto& node) {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, std::unique_ptr<ast::ModuleDef>>) {
                    if (node) {
                        walk(*node);
                    }
                }
            },
            item);
    }

    // A capability declared in an imported module is not in this AST, so its
    // interface is the only place its members are known. Registering it here
    // is what lets a consumer write `with FS.File = ...` and
    // `make Fake, implement: FS.File` against a capability it did not declare.
    if (m_importedInterfaces) {
        for (const auto& [name, interface] : m_importedInterfaces->modules) {
            if (!interface.isCapability) {
                continue;
            }
            m_capabilities.insert(name);
            if (m_traits.get(name)) {
                continue;
            }
            TraitDef td;
            td.name = name;
            // Every foul overload: `take(text: String)` and `take(count:
            // Integer)` are each required, and each implementation is held
            // to its own (kexhq/kex#623).
            for (const auto& [member, overloads] : interface.exports) {
                for (const auto& overload : overloads) {
                    // Foul members only — see the local branch above.
                    if (!overload.signature.isFoul) {
                        continue;
                    }
                    Signature sig = overload.signature;
                    sig.name = member;
                    td.requiredFunctions.push_back(std::move(sig));
                }
            }
            // `exports` is a hash map, so the loop above yields its members in
            // an order that differs between standard-library implementations.
            // A trait's required functions are its DICTIONARY LAYOUT — slot i
            // means one function to whoever builds the dictionary and another to
            // whoever indexes it — so an unsorted list makes the emitted code
            // depend on the host's hash order. It built and passed on macOS
            // and died `badarg` on Linux, on both glibc and musl
            // (kexhq/kex#143).
            std::stable_sort(
                td.requiredFunctions.begin(), td.requiredFunctions.end(),
                [](const Signature& a, const Signature& b) {
                    if (a.name != b.name) {
                        return a.name < b.name;
                    }
                    return a.params.size() < b.params.size();
                });
            m_traits.define(std::move(td));
        }
    }
}

auto TypeChecker::registerLocalConformances(const ast::Program& program) -> void {
    // A record declared in a module is known by its QUALIFIED name, so a
    // `make` block inside that module has to register its conformance under
    // the same name. Registering the bare one left `make Files, implement:
    // FS.File` inside `module Mock` conforming a type called `Files` that
    // nothing is, and `with FS.File = Mock.Files { ... }` was rejected as not
    // implementing the capability (kexhq/kex#143).
    auto registerOne = [this](const ast::MakeDef& def, const std::string& modulePath) {
        if (def.implements.empty() || !def.target) {
            return;
        }
        std::string typeName;
        if (const auto name = writtenMakeTarget(def.target, StructuralTarget::Excluded);
            name && name->parts.size() == 1) {
            typeName = name->parts[0];
        }
        // A type declared in a module of its own name and aliased beside it
        // (`type TimeUnit = TimeUnit.TimeUnit`): its values are typed by the
        // module's name, so `make TimeUnit, implement: Unit` claims for that
        // one too, or a TimeUnit is no Unit until the block is checked.
        const auto aliased = aliasedModuleType(typeName);
        static const std::vector<ImportSelection> kNoImports;
        const auto imports = m_makeImports.find(&def);
        for (const auto& written : def.implements) {
            const auto traitName = resolveTraitReference(
                written, modulePath,
                imports == m_makeImports.end() ? &kNoImports : &imports->second);
            for (const auto& key : conformanceKeys(def, typeName)) {
                registerConformance(def, key, traitName);
                if (!modulePath.empty()) {
                    registerConformance(def, modulePath + "." + key, traitName);
                }
            }
            if (!aliased.empty()) {
                registerConformance(def, aliased, traitName);
            }
        }
    };
    std::function<void(const ast::ModuleDef&, const std::string&)> walkModule =
        [&](const ast::ModuleDef& module, const std::string& prefix) {
            // A module nested in a file-header one arrives qualified already
            // (`Net.Socket.Mock`); prefixing it again registered its claims
            // under `Net.Socket.Net.Socket.Mock`, which no lookup asks for.
            const std::string path = ast::nestedModulePath(prefix, module.name);
            for (const auto& mi : module.body) {
                std::visit(
                    [&](const auto& mn) {
                        using MT = std::decay_t<decltype(mn)>;
                        if constexpr (std::is_same_v<MT, std::unique_ptr<ast::MakeDef>>) {
                            if (mn) {
                                registerOne(*mn, path);
                            }
                        } else if constexpr (std::is_same_v<MT, std::unique_ptr<ast::ModuleDef>>) {
                            if (mn) {
                                walkModule(*mn, path);
                            }
                        }
                    },
                    mi);
            }
        };
    for (const auto& item : program.items) {
        std::visit(
            [&](const auto& node) {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, std::unique_ptr<ast::MakeDef>>) {
                    if (node) {
                        registerOne(*node, "");
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::ModuleDef>>) {
                    if (node) {
                        walkModule(*node, "");
                    }
                }
            },
            item);
    }
}

auto TypeChecker::registerTraits(const ast::Program& program) -> void {
    kex::forEachTraitDef(
        program.items, [this](const ast::TraitDef& node, const std::string& modulePath) {
            TraitDef td;
            td.name = kex::traitIdentity(modulePath, node.name);
            // Its types are what its own module calls by their names.
            const auto outer = std::exchange(m_currentModulePath, modulePath);
            auto outerImports = m_declarationImports;
            if (const auto imports = m_traitImports.find(&node); imports != m_traitImports.end()) {
                m_declarationImports = imports->second;
            }
            td.paramKinds = node.typeParamArities;
            td.paramNames = node.typeParams;
            for (const auto& bodyItem : node.body) {
                std::visit(
                    [&](const auto& bi) {
                        using BT = std::decay_t<decltype(bi)>;
                        if constexpr (std::is_same_v<BT, std::unique_ptr<ast::TypeAnnotation>>) {
                            if (!bi) {
                                return;
                            }
                            const int varMark = m_nextTypeVar;
                            std::unordered_map<std::string, TypePtr> written;
                            auto sig = annotationToSignature(*bi, &written);
                            if (sig) {
                                sig->isFoul = bi->isFoul;
                                // Which of its letters are the trait's own parameters
                                // (`T` in `Folds<T>`), for the defaults that share them.
                                for (const auto& parameter : node.typeParams) {
                                    if (const auto found = written.find(parameter);
                                        found != written.end()) {
                                        if (const auto id = typeVariableId(found->second)) {
                                            m_traitParameterLetters[{td.name, sig->name}]
                                                                   [parameter] = *id;
                                        }
                                    }
                                }
                                // A trait over a constructor (`Functor<F<_>>`) writes its
                                // receiver, `F<A>`: the requirement is a function on any
                                // `F<…>` its bound allows, called on a value known only by
                                // that bound (`xs: F<Integer>`, §8.2).
                                if (!sig->params.empty() && sig->params[0] &&
                                    std::holds_alternative<TypeApp>(sig->params[0]->kind)) {
                                    auto asFunction = *sig;
                                    asFunction.makeModule = modulePath;
                                    // Its variables are each call's own: generalized.
                                    generalizeSignature(asFunction, varMark, nullptr, true);
                                    m_higherKindedRequirements[asFunction.name].push_back(
                                        std::move(asFunction));
                                }
                                td.requiredFunctions.push_back(std::move(*sig));
                            }
                        }
                        // FunctionDef items are default implementations: no
                        // signature of their own, but the NAME matters —
                        // every implementing type inherits it.
                        else if constexpr (std::is_same_v<BT, std::unique_ptr<ast::FunctionDef>>) {
                            if (bi) {
                                td.defaultFunctions.push_back(bi->name);
                                td.defaultBodies.push_back(bi->name);
                                if (bi->isFoul) {
                                    td.foulDefaults.push_back(bi->name);
                                }
                                for (const auto& clause : bi->clauses) {
                                    m_traitDefaultClauses[&clause] = td.name;
                                }
                                m_traitDefaults[td.name].push_back(bi.get());
                            }
                        }
                    },
                    bodyItem);
            }
            // A requirement with a body is a default its declaration types.
            for (const auto& bodyItem : node.body) {
                const auto* ann = std::get_if<std::unique_ptr<ast::TypeAnnotation>>(&bodyItem);
                if (ann && *ann &&
                    std::find(td.defaultBodies.begin(), td.defaultBodies.end(), (*ann)->name) !=
                        td.defaultBodies.end()) {
                    m_traitDefaultDeclarations[{td.name, (*ann)->name}] = ann->get();
                }
            }
            m_traits.define(std::move(td));
            m_currentModulePath = outer;
            m_declarationImports = std::move(outerImports);
        });
}

auto TypeChecker::linkRequiredTraits(const ast::Program& program) -> void {
    m_requiredTraitSites.clear();
    // What a trait's parameters are, for a message: `<F<_>>`, or "none".
    const auto shownParams = [](const TraitDef& trait) {
        if (trait.paramKinds.empty()) {
            return std::string{"no parameters"};
        }
        std::string shown;
        for (std::size_t i = 0; i < trait.paramKinds.size(); ++i) {
            const auto kind = trait.paramKinds[i];
            shown += shown.empty() ? "<" : ", ";
            shown += i < trait.paramNames.size() ? trait.paramNames[i] : std::string{"_"};
            for (std::size_t hole = 0; hole < kind; ++hole) {
                shown += hole == 0 ? "<_" : ", _";
            }
            shown += kind > 0 ? ">" : "";
        }
        return shown + ">";
    };
    std::vector<std::pair<std::string, const ast::TraitDef*>> linked;
    kex::forEachTraitDef(
        program.items, [&](const ast::TraitDef& node, const std::string& modulePath) {
            if (node.requiredTraits.empty()) {
                return;
            }
            const auto identity = kex::traitIdentity(modulePath, node.name);
            const auto* trait = m_traits.get(identity);
            if (!trait) {
                return;
            }
            std::vector<std::string> required;
            for (std::size_t i = 0; i < node.requiredTraits.size(); ++i) {
                const auto& written = node.requiredTraits[i];
                const auto at = i < node.requiredTraitLocations.size()
                                    ? node.requiredTraitLocations[i]
                                    : node.location;
                if (written.find('.') != std::string::npos) {
                    recordWithOwner(m_referencedModules, written);
                }
                std::vector<std::string> candidates;
                const auto name =
                    resolveTraitReference(written, modulePath, nullptr, true, &candidates);
                const auto* target = m_traits.get(name);
                if (!target) {
                    if (candidates.size() > 1) {
                        std::string listed;
                        for (const auto& candidate : candidates) {
                            listed += (listed.empty() ? "`" : ", `") + candidate + "`";
                        }
                        error(
                            diag::Code::AmbiguousTrait, at,
                            {{"name", written}, {"candidates", listed}});
                    } else {
                        error(diag::Code::UnknownTrait, at, {{"name", written}});
                    }
                    continue;
                }
                m_requiredTraitSites.emplace_back(at, name);
                // Given the requiring trait's parameters in order, so they
                // must be as many, of the same kinds: `Monad<F<_>>` builds on
                // `Functor<F<_>>`, never on `Monoid`.
                if (target->paramKinds != trait->paramKinds) {
                    error(
                        diag::Code::RequiredTraitKinds, at,
                        {{"trait", identity},
                         {"required", name},
                         {"requiredParams", shownParams(*target)},
                         {"traitParams", shownParams(*trait)}});
                    continue;
                }
                if (std::find(required.begin(), required.end(), name) == required.end()) {
                    required.push_back(name);
                }
            }
            m_traits.setRequiredTraits(identity, std::move(required));
            linked.emplace_back(identity, &node);
        });
    // A trait that comes back round to itself builds on nothing: reported, and
    // its requirements dropped, so no type is held to a circle.
    for (const auto& [identity, node] : linked) {
        const auto* trait = m_traits.get(identity);
        if (!trait) {
            continue;
        }
        for (const auto& required : trait->requiredTraits) {
            const auto closure = m_traits.requiredClosure(required);
            if (required == identity ||
                std::find(closure.begin(), closure.end(), identity) != closure.end()) {
                error(
                    diag::Code::RequiredTraitCycle, node->location,
                    {{"trait", identity}, {"required", required}});
                m_traits.setRequiredTraits(identity, {});
                break;
            }
        }
    }
}

// The identity of a trait reference written in module `scope`, against the
// imports in effect there (`imports`, or the checker's current ones when
// null) — kex::resolveTraitName's rules. `lastResort` allows its final step,
// a trait exactly one module declares; a type annotation leaves it out, so a
// name that is some other module's record is never taken for a trait.
auto TypeChecker::resolveTraitReference(
    const std::string& written,
    const std::string& scope,
    const std::vector<ImportSelection>* imports,
    bool lastResort,
    std::vector<std::string>* ambiguous) const -> std::string {
    const auto bare = written.substr(written.rfind('.') + 1);
    std::vector<std::string> modules;
    std::string throughAlias;
    auto consider = [&](const ImportSelection& import) {
        // `using Geo, as: G` then `G.Shape`.
        if (import.alias && written.starts_with(*import.alias + ".")) {
            throughAlias = import.module + written.substr(import.alias->size());
        }
        if (!resolve_core::usingSelectsName(bare, import.onlyNames, import.exceptNames)) {
            return;
        }
        modules.push_back(import.module);
    };
    if (imports) {
        for (auto import = imports->rbegin(); import != imports->rend(); ++import) {
            consider(*import);
        }
    } else {
        anyImport([&](const ImportSelection& import) {
            consider(import);
            return false;
        });
    }
    const auto known = [this](const std::string& name) { return m_traits.get(name) != nullptr; };
    if (!throughAlias.empty() && known(throughAlias)) {
        return throughAlias;
    }
    const auto eachKnown = [&](const auto& visit) {
        if (!lastResort) {
            return;
        }
        for (const auto& [name, _] : m_traits.all()) {
            visit(name);
        }
    };
    return kex::resolveTraitName(written, scope, modules, known, eachKnown, ambiguous);
}

auto TypeChecker::eachTypeDef(
    const ast::Program& program,
    const std::function<void(const ast::TypeDef&, bool isPrivate)>& visit) -> void {
    const auto outer = m_currentModulePath;
    const auto walk = [&](const auto& self, const auto& items, bool isPrivate) -> void {
        for (const auto& item : items) {
            std::visit(
                [&](const auto& node) {
                    using T = std::decay_t<decltype(node)>;
                    if constexpr (std::is_same_v<T, std::unique_ptr<ast::TypeDef>>) {
                        if (node) {
                            visit(*node, isPrivate);
                        }
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::ModuleDef>>) {
                        if (node) {
                            const auto enclosing = m_currentModulePath;
                            m_currentModulePath =
                                enclosing.empty() || node->name.rfind(enclosing + ".", 0) == 0
                                    ? node->name
                                    : enclosing + "." + node->name;
                            m_moduleFiles.emplace(m_currentModulePath, node->location.file);
                            self(self, node->body, false);
                            m_currentModulePath = enclosing;
                        }
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::VisibilityBlock>>) {
                        if (node) {
                            self(self, node->items, !node->isPublic);
                        }
                    }
                },
                item);
        }
    };
    walk(walk, program.items, false);
    m_currentModulePath = outer;
}

namespace {
enum class AliasForm { None, Computed, Name, Structure };

// The types a `type` declaration only gives another name to, as against one
// that declares a type of its own (an ADT, a distinct type, an opaque one).
auto aliasForm(const ast::TypeDef& def) -> AliasForm {
    if (!def.variants || def.isDistinct) {
        return AliasForm::None;
    }
    if (def.variants->size() == 1) {
        const auto& only = def.variants->front()->kind;
        if (std::holds_alternative<ast::TypeQuery>(only)) {
            return AliasForm::Computed;
        }
        // A single type name. A leading `|` opts out, declaring a one-variant
        // ADT instead. An APPLIED generic is one too: `type ReadOnlyFile =
        // FileHandle<CanRead, CannotWrite>` looks constructor-shaped to the
        // check below, and became an opaque type matching not even the type it
        // aliases (kexhq/kex#173).
        const auto* generic = std::get_if<ast::GenericType>(&only);
        if (!def.leadingPipe &&
            (std::holds_alternative<ast::TypeName>(only) || (generic && generic->applied))) {
            return AliasForm::Name;
        }
    }
    // An ADT only when EVERY variant is constructor-shaped, the bar
    // `registerAdt` sets. A union mixing a bare name with a QUALIFIED one
    // (`type Reply = String | Web.Flat`) satisfied neither, and `Reply` then
    // existed nowhere: a qualified member means a union of TYPES.
    return std::all_of(
               def.variants->begin(), def.variants->end(),
               [](const auto& v) { return extractConstructorName(v).has_value(); })
               ? AliasForm::None
               : AliasForm::Structure;
}

} // namespace

auto TypeChecker::registerTypeAliases(const ast::Program& program) -> void {
    // Every alias is declared before any body is read: a body may name one
    // declared below it, or in a module further on.
    eachTypeDef(program, [&](const ast::TypeDef& def, bool isPrivate) {
        if (aliasForm(def) == AliasForm::None) {
            return;
        }
        const auto identity = kex::mangle::qualify(m_currentModulePath, def.name);
        m_moduleAliasMembers[m_currentModulePath][def.name] = identity;
        m_programAliases[identity] = {
            m_currentModulePath, def.name, std::string(def.location.file), isPrivate};
        // The prelude's alias of that name stays, for the modules that mean it.
        if (auto prelude = m_typeAliases.extract(identity)) {
            prelude.key() = preludeRecordKey(identity);
            m_typeAliases.insert(std::move(prelude));
        }
    });
    // A body names types the way its own module sees them: `type Handler =
    // Request -> Response` inside `module Http` means Http's records, not a
    // same-named record some other module exports.
    eachTypeDef(program, [&](const ast::TypeDef& def, bool) {
        const auto identity = kex::mangle::qualify(m_currentModulePath, def.name);
        if (def.variants && def.isDistinct) {
            std::unordered_map<std::string, TypePtr> vars;
            for (size_t i = 0; i < def.typeParams.size(); ++i) {
                vars[def.typeParams[i]] = Type::genericLetter(-static_cast<int>(i + 1));
            }
            ImportedDistinctType info{
                def.typeParams, resolveTypeExpr(*def.variants->front(), vars)};
            m_programDistinctTypes.insert(def.name);
            m_programDistinctTypes.insert(identity);
            m_distinctTypes[def.name] = info;
            m_distinctTypes[identity] = std::move(info);
            return;
        }
        switch (aliasForm(def)) {
            case AliasForm::None: return;
            case AliasForm::Computed:
                // `type Row = Type.returnedBy(parseRow)` resolves against function
                // signatures, which are registered after this pass.
                m_computedAliases.push_back(
                    {identity, &std::get<ast::TypeQuery>(def.variants->front()->kind),
                     m_currentModulePath});
                return;
            case AliasForm::Name: {
                // `type Handler = Handler` names the one outside.
                m_aliasBeingNamed = identity;
                auto body = typeDefToType(def);
                m_aliasBeingNamed.clear();
                // Nothing outside has the name: a cycle of one (reportAliasCycles).
                if (const auto* named = std::get_if<NamedType>(&body->kind);
                    named && named->name == def.name && !m_recordFields.count(def.name) &&
                    !m_adtDeclarations.contains(def.name) && !m_traits.lookup(def.name)) {
                    body = Type::named(identity);
                }
                m_typeAliases[identity] = std::move(body);
                return;
            }
            case AliasForm::Structure:
                // In scope in its own body: `type Value = Integer | [Value]`.
                m_typeAliases[identity] = typeDefToType(def);
                return;
        }
    });
}

auto TypeChecker::reportAliasCycles(const ast::Program& program) -> void {
    // The aliases the program declares, in source order, by identity.
    std::vector<std::pair<const ast::TypeDef*, std::string>> declared;
    eachTypeDef(program, [&](const ast::TypeDef& def, bool) {
        if (auto identity = kex::mangle::qualify(m_currentModulePath, def.name);
            m_programAliases.contains(identity) && m_typeAliases.contains(identity)) {
            declared.emplace_back(&def, std::move(identity));
        }
    });

    // An alias's expansion goes from alias to alias exactly as
    // expandTypeAliases does — by the identity its body holds, a key of
    // m_typeAliases — until it reaches a type that is not an alias. Through
    // structure it is not followed: `type Tree = [Tree]` reaches a list.
    const auto nextAlias = [&](const std::string& identity) -> std::optional<std::string> {
        const auto alias = m_typeAliases.find(identity);
        if (alias == m_typeAliases.end() || !alias->second) {
            return std::nullopt;
        }
        const auto* named = std::get_if<NamedType>(&alias->second->kind);
        if (!named || named->shadowsPrelude || !m_typeAliases.contains(named->name)) {
            return std::nullopt;
        }
        return named->name;
    };
    std::vector<std::string> cyclic;
    for (const auto& [def, identity] : declared) {
        std::vector<std::string> path{identity};
        for (auto next = nextAlias(identity); next; next = nextAlias(*next)) {
            if (std::find(path.begin(), path.end(), *next) != path.end()) {
                error(
                    diag::Code::AliasCycle, def->location, {{"name", def->name}, {"again", *next}});
                cyclic.push_back(identity);
                break;
            }
            path.push_back(*next);
        }
    }
    // Reported once each; what is left must not send another walk around.
    for (const auto& name : cyclic) {
        m_typeAliases[name] = Type::unknown();
    }
}

auto TypeChecker::annotationToSignature(
    const ast::TypeAnnotation& ann, std::unordered_map<std::string, TypePtr>* sharedGenericVars)
    -> std::optional<Signature> {
    if (!ann.type) {
        return std::nullopt;
    }
    // Its types are spelled against the `using`s above it: `Wrap` under
    // `using Web.Plugs, only: [Wrap]` is that unit's alias.
    struct RestoreImports {
        std::vector<ImportSelection>& slot;
        std::vector<ImportSelection> saved;
        explicit RestoreImports(std::vector<ImportSelection>& imports)
            : slot(imports), saved(imports) {}
        RestoreImports(const RestoreImports&) = delete;
        auto operator=(const RestoreImports&) -> RestoreImports& = delete;
        ~RestoreImports() {
            slot = std::move(saved);
        }
    };
    std::optional<RestoreImports> restore;
    if (const auto imports = m_annotationImports.find(&ann); imports != m_annotationImports.end()) {
        restore.emplace(m_declarationImports);
        m_declarationImports = imports->second;
    }
    // Unroll `A -> B -> C` (right-nested FunctionType) into params=[A,B], result=C.
    // `A -> B -> C` and `A -> (B -> C)` build the identical right-nested
    // FunctionType tree — the parens are otherwise transparent grouping — so
    // the two-parameter curry and the one-parameter function-returning-a-
    // function are indistinguishable without `parenthesized`. It only
    // matters once we are already inside the chain: the ANNOTATION's own
    // outermost node may itself be a redundant `(A -> B)`, which unrolls
    // exactly like unparenthesized `A -> B` would.
    std::unordered_map<std::string, TypePtr> ownGenericVars;
    auto& genericVars = sharedGenericVars ? *sharedGenericVars : ownGenericVars;
    std::vector<TypePtr> params;
    const ast::TypeExpr* cur = ann.type.get();
    bool firstNode = true;
    while (cur) {
        auto* ft = std::get_if<ast::FunctionType>(&cur->kind);
        if (!ft || (!firstNode && cur->parenthesized)) {
            break;
        }
        params.push_back(ft->param ? resolveTypeExpr(*ft->param, genericVars) : Type::unknown());
        cur = ft->result.get();
        firstNode = false;
    }
    TypePtr result = cur ? resolveTypeExpr(*cur, genericVars) : Type::unknown();
    // A curried/higher-order signature spelled through a TRANSPARENT alias
    // (`type Fn = Integer -> Integer; type Wrap = Fn -> Fn`) has no
    // `FunctionType` node in the annotation's own AST at all — `cur` is just
    // the bare name `Wrap` — so the syntax-level unrolling loop above never
    // runs, and `result` ends up holding the alias's ENTIRE resolved arrow
    // type as if it were the return value of a zero-parameter signature
    // (kexhq/kex#375). `resolveTypeExpr` already resolved `Wrap` all the way
    // through to its structural `FuncType` (m_typeAliases stores each alias
    // fully resolved, not just one layer), so unroll THAT the same way the
    // syntax-level loop above unrolls an explicit `(A -> B) -> (C -> D)`
    // (kexhq/kex#366 fixed the miscount for that spelling; this is the same
    // count run on the alias's resolved type instead of its surface syntax).
    if (params.empty()) {
        if (auto* resolvedFunc = std::get_if<FuncType>(&result->kind)) {
            params = resolvedFunc->params;
            result = resolvedFunc->result;
        }
    }
    // Non-function annotation (e.g. `x : Int`): a zero-param constant whose
    // type IS the annotated type. Recorded per contract, so an interface
    // states the contract as the checker resolved it.
    Signature signature{ann.name, std::move(params), result};
    signature.declaredAt = ann.location;
    m_contractSignatures[&ann] = quantifiedContract(signature);
    return signature;
}

auto TypeChecker::registerDeclaredSignatures(const ast::Program& program) -> void {
    auto add = [&](const ast::TypeAnnotation& ann, const std::string& modulePath) {
        // A contract's type variables are its own generics: `ident : T -> T`
        // binds T per call, as an inline `let ident(x: T) -> T` does.
        const int varMark = m_nextTypeVar;
        auto sig = annotationToSignature(ann);
        if (!sig) {
            return;
        }
        generalizeSignature(*sig, varMark, nullptr, true);
        sig->declaringModule = modulePath;
        // Declared annotation wins — stored first so checkFunctionDef
        // can find it and verify the body against the declared type.
        m_annotationDeclared.insert(ann.name);
        const auto key = modulePath + "\n" + ann.name;
        m_annotationArities[key].insert(sig->params.size());
        checkRepeatedDeclaration(ann, *sig, key);
        m_scopedDeclaredSignatures[key].push_back(*sig);
        auto& sigs = m_userSignatures[ann.name];
        // Insert declared sig at front, replacing any same-arity inferred
        // one that was somehow already there (shouldn't happen in pre-pass
        // ordering, but guard for safety).
        sigs.insert(sigs.begin(), std::move(*sig));
    };
    for (const auto& item : program.items) {
        if (auto* ann = std::get_if<std::unique_ptr<ast::TypeAnnotation>>(&item); ann && *ann) {
            add(**ann, "");
        } else if (auto* mod = std::get_if<std::unique_ptr<ast::ModuleDef>>(&item); mod && *mod) {
            registerDeclaredSignaturesInModule(**mod);
        }
    }
}

auto TypeChecker::registerDeclaredSignaturesInModule(
    const ast::ModuleDef& mod, const std::string& parentPath) -> void {
    const auto modulePath = ast::nestedModulePath(parentPath, mod.name);
    const auto previousModule = m_currentModulePath;
    m_currentModulePath = modulePath;
    auto importsFor = [&](const std::string& name) -> const std::vector<ImportSelection>* {
        for (const auto& item : mod.body) {
            if (const auto* fn = std::get_if<std::unique_ptr<ast::FunctionDef>>(&item);
                fn && *fn && (*fn)->name == name) {
                if (auto found = m_functionImports.find(fn->get());
                    found != m_functionImports.end()) {
                    return &found->second;
                }
            }
            if (const auto* visibility = std::get_if<std::unique_ptr<ast::VisibilityBlock>>(&item);
                visibility && *visibility) {
                for (const auto& visible : (*visibility)->items) {
                    if (const auto* fn = std::get_if<std::unique_ptr<ast::FunctionDef>>(&visible);
                        fn && *fn && (*fn)->name == name) {
                        if (auto found = m_functionImports.find(fn->get());
                            found != m_functionImports.end()) {
                            return &found->second;
                        }
                    }
                }
            }
        }
        return nullptr;
    };
    auto add = [this, &modulePath,
                &importsFor](const ast::TypeAnnotation& ann, bool exposeUnqualified) {
        const auto previousImports = m_declarationImports;
        if (const auto* imports = importsFor(ann.name)) {
            m_declarationImports = *imports;
        }
        const int varMark = m_nextTypeVar;
        auto sig = annotationToSignature(ann);
        m_declarationImports = previousImports;
        if (!sig) {
            return;
        }
        generalizeSignature(*sig, varMark, nullptr, true);
        sig->declaringModule = modulePath;
        m_annotationDeclared.insert(ann.name);
        const auto key = modulePath + "\n" + ann.name;
        m_annotationArities[key].insert(sig->params.size());
        checkRepeatedDeclaration(ann, *sig, key);
        m_scopedDeclaredSignatures[key].push_back(*sig);
        // Reachable qualified before its definition is checked, so a call
        // above the definition resolves to it (#103). Not marked published:
        // the definition's own check still replaces this with what it checks.
        if (!m_qualifiedPublished.contains(kex::mangle::qualify(modulePath, ann.name))) {
            m_userSignatures[kex::mangle::qualify(modulePath, ann.name)].push_back(*sig);
        }
        if (exposeUnqualified) {
            m_userSignatures[ann.name].insert(m_userSignatures[ann.name].begin(), std::move(*sig));
        }
    };
    for (const auto& item : mod.body) {
        if (auto* ann = std::get_if<std::unique_ptr<ast::TypeAnnotation>>(&item); ann && *ann) {
            add(**ann, true);
        } else if (auto* visibility = std::get_if<std::unique_ptr<ast::VisibilityBlock>>(&item);
                   visibility && *visibility) {
            for (const auto& visible : (*visibility)->items) {
                if (auto* visibleAnn = std::get_if<std::unique_ptr<ast::TypeAnnotation>>(&visible);
                    visibleAnn && *visibleAnn) {
                    add(**visibleAnn, false);
                }
            }
        } else if (auto* nested = std::get_if<std::unique_ptr<ast::ModuleDef>>(&item);
                   nested && *nested) {
            registerDeclaredSignaturesInModule(**nested, modulePath);
        }
    }
    m_currentModulePath = previousModule;
}

auto TypeChecker::checkRepeatedDeclaration(
    const ast::TypeAnnotation& ann, const Signature& sig, const std::string& key) -> void {
    const auto found = m_scopedDeclaredSignatures.find(key);
    if (found == m_scopedDeclaredSignatures.end()) {
        return;
    }
    // Another type is an overload (`speak : Dog -> String` beside `speak :
    // Cat -> String`); the same one again is a repeat. Each declaration's
    // type variables are its own, so a repeated generic one is not caught.
    for (const auto& earlier : found->second) {
        if (earlier.params.size() != sig.params.size() || !typesEqual(earlier.result, sig.result)) {
            continue;
        }
        bool same = true;
        for (std::size_t i = 0; i < sig.params.size() && same; ++i) {
            same = typesEqual(earlier.params[i], sig.params[i]);
        }
        if (same) {
            const auto type = sig.params.empty() ? sig.result : Type::func(sig.params, sig.result);
            error(
                diag::Code::RepeatedDeclaration, ann.location,
                {{"name", ann.name}, {"type", typeToString(type)}});
            return;
        }
    }
}

auto TypeChecker::registerMakeSignature(const ast::MakeDef& def, const std::string& modulePath)
    -> void {
    // Every function name this block defines, private ones included. Only the
    // NAME is needed here: it answers "does this function exist anywhere?" for
    // the unknown-function report, which is name-based by design.
    auto noteName = [&](const ast::FunctionDef& fn) { m_makeFunctionNames.insert(fn.name); };
    for (const auto& item : def.body) {
        if (const auto* fn = std::get_if<std::unique_ptr<ast::FunctionDef>>(&item)) {
            if (*fn) {
                noteName(**fn);
            }
        } else if (
            const auto* visibility = std::get_if<std::unique_ptr<ast::VisibilityBlock>>(&item)) {
            if (!*visibility) {
                continue;
            }
            for (const auto& inner : (*visibility)->items) {
                if (const auto* vfn = std::get_if<std::unique_ptr<ast::FunctionDef>>(&inner)) {
                    if (*vfn) {
                        noteName(**vfn);
                    }
                }
            }
        }
    }
    if (!def.target) {
        return;
    }
    // The target names a type the way source inside the module does, so it has
    // to resolve in that module's scope. Without this a `make Server` inside
    // `module CollisionWeb` resolved bare `Server` through the global
    // unique-suffix fallback and registered its functions against the prelude's
    // `Web.Server`, which checkMakeDef (which does set the path) then
    // registered a second time under the right name.
    const auto previousModulePath = m_currentModulePath;
    m_currentModulePath = modulePath;
    struct PathRestore {
        std::string& target;
        const std::string& saved;
        ~PathRestore() {
            target = saved;
        }
    } pathRestore{m_currentModulePath, previousModulePath};
    // And against the names that module imported: a `textColumn :> Atom ->
    // TextColumn` under `using Harmat.Schema, only: [TextColumn]` otherwise
    // answered a bare `TextColumn` that no `==` or `||` overload is
    // declared for, once the call was made from another module
    // (kexhq/kex#532).
    struct ImportsRestore {
        std::vector<ImportSelection>& target;
        std::vector<ImportSelection> saved;
        ~ImportsRestore() {
            target = std::move(saved);
        }
    } importsRestore{m_declarationImports, m_declarationImports};
    if (auto imports = m_makeImports.find(&def); imports != m_makeImports.end()) {
        m_declarationImports = imports->second;
    }
    std::unordered_map<std::string, TypePtr> targetVars;
    // Where the target's own variables (`X` in `make List<X>`) start; see
    // the generalizeSignature call below.
    const int targetVarMark = m_nextTypeVar;
    auto receiver = resolveTypeExpr(*def.target, targetVars);
    const auto receiverBounds = makeReceiverBounds(def);
    // `This<B>` in this block's signatures fills the target's holes.
    const auto savedMakeHoles = std::exchange(m_currentMakeHoles, ast::makeTypeLambdaHoles(def));
    struct RestoreHoles {
        std::vector<std::size_t>& target;
        std::vector<std::size_t> saved;
        ~RestoreHoles() {
            target = std::move(saved);
        }
    } restoreHoles{m_currentMakeHoles, savedMakeHoles};
    // Every function this block defines, keyed by the RECEIVER it answers on —
    // needed before the body is checked, when the function's own signature is
    // not registered yet. A sibling defined lower in the block (a `private
    // do` helper especially) is then missing from the call-site candidate
    // list, and a same-named import's mismatch read as this call's error
    // (kexhq/kex#292).
    {
        auto record = [&](const ast::FunctionDef& fn) {
            auto& owners = m_makeFunctionReceivers[fn.name];
            auto resolvedReceiver = resolve(receiver);
            if (std::none_of(owners.begin(), owners.end(), [&](const TypePtr& existing) {
                    return typesEqual(existing, resolvedReceiver);
                })) {
                owners.push_back(std::move(resolvedReceiver));
            }
            auto& arities = m_makeFunctionArities[fn.name];
            for (const auto& clause : fn.clauses) {
                const auto required = static_cast<std::size_t>(std::count_if(
                    clause.params.begin(), clause.params.end(),
                    [](const ast::Param& param) { return !param.defaultValue; }));
                arities.emplace_back(required + 1, clause.params.size() + 1);
            }
        };
        for (const auto& item : def.body) {
            if (const auto* fn = std::get_if<std::unique_ptr<ast::FunctionDef>>(&item)) {
                if (*fn) {
                    record(**fn);
                }
            } else if (
                const auto* visibility =
                    std::get_if<std::unique_ptr<ast::VisibilityBlock>>(&item)) {
                if (!*visibility) {
                    continue;
                }
                for (const auto& inner : (*visibility)->items) {
                    if (const auto* vfn = std::get_if<std::unique_ptr<ast::FunctionDef>>(&inner)) {
                        if (*vfn) {
                            record(**vfn);
                        }
                    }
                }
            }
        }
    }
    // Record which of these functions a `private do ... end` block hides, now
    // that the receiver type has a name to key them by.
    if (auto* named = std::get_if<NamedType>(&receiver->kind)) {
        for (const auto& item : def.body) {
            if (const auto* visibility = std::get_if<std::unique_ptr<ast::VisibilityBlock>>(&item);
                visibility && *visibility && !(*visibility)->isPublic) {
                for (const auto& inner : (*visibility)->items) {
                    if (const auto* vfn = std::get_if<std::unique_ptr<ast::FunctionDef>>(&inner);
                        vfn && *vfn) {
                        m_privateMakeFunctions[named->name + "#" + (*vfn)->name].insert(modulePath);
                    }
                }
            }
        }
    }
    std::unordered_set<std::string> slotNames;
    // Whether each slot's sender waits: `false` for an `async slot`.
    std::unordered_map<std::string, bool> slotWaits;
    if (def.isServing) {
        checkServingDeclarations(def);
        const auto note = [&](const ast::FunctionDef& fn) {
            if (fn.isSlot) {
                slotNames.insert(fn.name);
                slotWaits.emplace(fn.name, !fn.isAsync);
            }
        };
        for (const auto& item : def.body) {
            if (const auto* fn = std::get_if<std::unique_ptr<ast::FunctionDef>>(&item); fn && *fn) {
                note(**fn);
            } else if (const auto* block =
                           std::get_if<std::unique_ptr<ast::VisibilityBlock>>(&item);
                       block && *block) {
                for (const auto& inner : (*block)->items) {
                    if (const auto* fn = std::get_if<std::unique_ptr<ast::FunctionDef>>(&inner);
                        fn && *fn) {
                        note(**fn);
                    }
                }
            }
        }
        if (const auto* named = std::get_if<NamedType>(&resolve(receiver)->kind)) {
            auto& slots = m_servingSlots[named->name];
            slots.insert(slotWaits.begin(), slotWaits.end());
        }
    }
    m_slotFunctionNames.insert(slotNames.begin(), slotNames.end());

    // A slot as its sender sees it (senderSignature).
    auto remoteSlotSignature = [&](const Signature& handler, bool waits) -> Signature {
        return senderSignature(
            handler, receiver, waits, [&](const TypePtr& type) { return resolve(type); });
    };
    // An `async slot` on `self.after(d)`: its message is scheduled, and the
    // call returns the Timer.
    auto delayedSlotSignature = [&](const Signature& handler) -> Signature {
        Signature delayed = handler;
        delayed.params.front() = Type::named("Delayed", {receiver});
        delayed.result = Type::named("Timer");
        delayed.isFoul = true;
        return delayed;
    };
    const auto addDelayed = [&](std::vector<Signature>& existing, const Signature& handler) {
        auto delayed = delayedSlotSignature(handler);
        if (std::none_of(existing.begin(), existing.end(), [&](const Signature& other) {
                return sameParameters(other, delayed) && other.makeModule == delayed.makeModule;
            })) {
            existing.push_back(std::move(delayed));
        }
    };

    const auto foulDefinitions = ast::foulDefinitions(def.body);

    for (const auto& item : def.body) {
        auto add = [&](const std::unique_ptr<ast::TypeAnnotation>& ann) {
            if (!ann) {
                return;
            }
            // `This` in `+ :> This -> This` is the receiver, as it is in a
            // `let` signature (see preRegister): resolved without the make
            // block entered, it stayed the literal placeholder, and
            // `a + b` reported "expects argument 2 to be This, but got Rv".
            const bool wasInMakeBlock = m_inMakeBlock;
            const auto previousMakeType = m_currentMakeType;
            m_inMakeBlock = true;
            m_currentMakeType = receiver;
            auto sig = annotationToSignature(*ann, &targetVars);
            m_inMakeBlock = wasInMakeBlock;
            m_currentMakeType = previousMakeType;
            if (!sig) {
                return;
            }
            // An `async slot` answers nothing: under `::>` its types are its
            // arguments (`signal ::> Signal`), unless the last is `Async`.
            const auto waits = slotWaits.find(ann->name);
            const bool slotWaitsHere = waits == slotWaits.end() || waits->second;
            if (def.isServing && ann->implicitFrom && !slotWaitsHere) {
                const auto* named = std::get_if<NamedType>(&resolve(sig->result)->kind);
                if (!(named && named->name == kex::names::kAsyncType)) {
                    sig->params.push_back(sig->result);
                    sig->result = Type::voidType();
                    if (sig->requiredParams) {
                        ++*sig->requiredParams;
                    }
                }
            }
            // `:` writes every parameter, the receiver first (`same? : This ->
            // This -> Bool`); `:>` and `::>` leave it out.
            const bool whole = !ann->implicitThis && !ann->implicitFrom;
            const auto first = sig->params.empty() ? nullptr : resolve(sig->params.front());
            const bool writesReceiver =
                whole && first && !std::holds_alternative<TypeVar>(first->kind) &&
                argMatchesParam(receiver, first) && argMatchesParam(first, receiver);
            if (whole && !writesReceiver) {
                m_receiverlessSignatures.insert(ann.get());
            }
            if (!writesReceiver) {
                sig->params.insert(sig->params.begin(), receiver);
            }
            sig->isFoul = sig->isFoul || foulDefinitions.contains(ann->name);
            // The target's `X` is one inference variable for the whole block.
            // Left as it is, every `[X]` signature shared it: a stdlib checked
            // from source bound it to String at `pieces.get(1, "")`, and
            // `this.args.first` then answered String in another file. The
            // prelude interface stores these as per-call placeholders, and
            // this makes the source agree.
            generalizeSignature(*sig, targetVarMark, nullptr, true);
            m_annotatedFunctions.insert(ann->name);
            noteAnnotatedReceiver(ann->name, receiver, *sig, modulePath);
            // Skip a signature already registered with the same parameters —
            // the same guard checkFunctionDef applies. A prelude type whose
            // function is registered both from the imported interface and from
            // the `:>` annotation in its own source otherwise ends up with two
            // identical entries, and overload resolution reports the call
            // ambiguous against ITSELF: `m.get(1, "")` on a Regex.Match (the
            // documented example) failed with the same signature printed twice.
            auto& existing = m_receiverSignatures[ann->name];
            const bool duplicate =
                std::any_of(existing.begin(), existing.end(), [&](const Signature& other) {
                    return sameParameters(other, *sig) && other.makeModule == modulePath;
                });
            sig->makeModule = modulePath;
            sig->typeValueOwner = typeValueOwner(receiver);
            sig->receiverBounds = receiverBounds;
            if (!duplicate) {
                existing.push_back(*sig);
            }
            if (def.isServing && slotNames.count(ann->name)) {
                auto remote = remoteSlotSignature(*sig, slotWaitsHere);
                const bool remoteDuplicate =
                    std::any_of(existing.begin(), existing.end(), [&](const Signature& other) {
                        return sameParameters(other, remote) && other.makeModule == modulePath;
                    });
                if (!remoteDuplicate) {
                    existing.push_back(std::move(remote));
                }
                if (!slotWaitsHere) {
                    addDelayed(existing, *sig);
                }
            }
        };
        if (auto* ann = std::get_if<std::unique_ptr<ast::TypeAnnotation>>(&item)) {
            add(*ann);
        } else if (auto* visibility = std::get_if<std::unique_ptr<ast::VisibilityBlock>>(&item);
                   visibility && *visibility) {
            for (const auto& visible : (*visibility)->items) {
                if (auto* visibleAnn =
                        std::get_if<std::unique_ptr<ast::TypeAnnotation>>(&visible)) {
                    add(*visibleAnn);
                }
            }
        }
    }

    const auto noteDefinition = [&](const std::unique_ptr<ast::FunctionDef>& function) {
        if (!function) {
            return;
        }
        for (const auto& clause : function->clauses) {
            const auto all = ast::makeFunctionArity(clause) - 1;
            auto least = all;
            for (auto param = clause.params.rbegin();
                 param != clause.params.rend() && param->defaultValue && least > 0; ++param) {
                --least;
            }
            for (auto arity = least; arity <= all; ++arity) {
                m_definedReceiverKeys[function->name].insert(
                    {modulePath, annotatedReceiverKey(receiver, arity)});
            }
        }
    };
    for (const auto& item : def.body) {
        if (const auto* function = std::get_if<std::unique_ptr<ast::FunctionDef>>(&item)) {
            noteDefinition(*function);
        } else if (const auto* visibility =
                       std::get_if<std::unique_ptr<ast::VisibilityBlock>>(&item);
                   visibility && *visibility) {
            for (const auto& inner : (*visibility)->items) {
                if (const auto* hidden = std::get_if<std::unique_ptr<ast::FunctionDef>>(&inner)) {
                    noteDefinition(*hidden);
                }
            }
        }
    }

    // A function written as a plain `let` — no `:>` — was registered only when
    // its make block was CHECKED, which is after every top-level function body.
    // So `let grow(c: Crate) = c.doubled` found no `doubled` at all and typed
    // as unknown, while the identical call inside `main` (checked last) worked.
    // Registering the declared shape here makes the function visible to whatever
    // is checked first; the body still refines it later.
    // `letters`: what an inherited default reads its letters as, the target's
    // and the trait's parameters as this type's claim fills them.
    const auto preRegister = [&](const ast::FunctionDef& function,
                                 const ast::FunctionClause& clause, bool inherited = false,
                                 std::unordered_map<std::string, TypePtr>* letters = nullptr) {
        auto& vars = letters ? *letters : targetVars;
        // After an explicit receiver if the function matches one (`let
        // factor(@Px)` in `make CssUnit`): that first parameter IS the receiver,
        // so the arity gains none. A parameter matched by a literal, `_` or a
        // name (`let productKind(:mass, :acceleration)`) takes any value, typed
        // by the body like an untyped name; a constructor or structure pattern,
        // or a type-selector argument (`let to(String)`), is not a parameter
        // type at all, and the function registers when its body is checked.
        const bool explicitReceiver = ast::takesReceiverPattern(clause);
        // Only THIS type's own `:>` contract for `function.name` at this arity
        // should defer to it — an unrelated type's same-named annotation
        // (Char's `string :> String` vs. Input's own plain `let string(...)`)
        // must not block this type's function from registering at all (#251),
        // and neither must its own contract for another arity: String's
        // `split :> String -> [String]` kept `split(sep, limit: Integer)`
        // from registering, and `this.split(pattern, 2)` in the prelude was
        // left to the value at run time.
        if (hasAnnotatedSignatureForReceiver(
                function.name, receiver, clause.params.size() - (explicitReceiver ? 1 : 0),
                modulePath)) {
            return;
        }
        const auto takesAnyValue = [](const ast::Param& param) {
            if (!param.pattern) {
                return param.name.has_value();
            }
            const auto& kind = (*param.pattern)->kind;
            return std::holds_alternative<ast::LiteralPattern>(kind) ||
                   std::holds_alternative<ast::WildcardPattern>(kind) ||
                   std::holds_alternative<ast::VarPattern>(kind);
        };
        for (std::size_t i = explicitReceiver ? 1 : 0; i < clause.params.size(); ++i) {
            if (!takesAnyValue(clause.params[i])) {
                return;
            }
        }
        Signature signature;
        signature.name = function.name;
        signature.isFoul = function.isFoul;
        signature.params.push_back(receiver);
        // A param or return type written as `This` needs `m_currentMakeType`
        // set to resolve to `receiver` — `resolveTypeExpr`'s only path for
        // it — but this pre-pass runs before any make block is "entered" for
        // checking, so neither was set here otherwise. Without this, a
        // function's `This` self-registered as the literal, unsubstituted
        // placeholder rather than `receiver`: harmless for a type with its
        // own separate `:>` contract (nothing here gets consulted for it),
        // but `m_annotatedFunctions` is name-only, not receiver-scoped, so a
        // function sharing a NAME with some UNRELATED type's `:>`-annotated
        // one (`Router`'s inline-only `+`, next to `Stack`/`Queue`/`Set`'s
        // own separately-declared `+`) still matched itself back out of
        // this very table later, comparing its real inline `-> This`
        // (resolved correctly, in the real per-clause check) against this
        // stale, self-registered "This" — reporting the two as disagreeing
        // (kexhq/rodolfo's docs/kex-issues.md #27, follow-up: reachable
        // simply by `using` any stdlib module that pulls in a same-named
        // `:>`-annotated function, `URI`'s `query` next to Rodolfo's own
        // `Context.query` being the original trigger).
        const bool wasInMakeBlock = m_inMakeBlock;
        const auto previousMakeType = m_currentMakeType;
        m_inMakeBlock = true;
        m_currentMakeType = receiver;
        for (std::size_t i = explicitReceiver ? 1 : 0; i < clause.params.size(); ++i) {
            signature.params.push_back(
                clause.params[i].type ? resolveTypeExpr(**clause.params[i].type, vars)
                : literalParameterType(clause, clause.params[i])
                    ? literalParameterType(clause, clause.params[i])
                    : freshTypeVar());
        }
        if (clause.returnAnnotation) {
            signature.result = resolveTypeExpr(**clause.returnAnnotation, vars);
        } else {
            // Left for the body to decide (m_pendingResults).
            signature.result = freshTypeVar();
            const int id = std::get<TypeVar>(signature.result->kind).id;
            if (inherited) {
                m_inheritedPendingResults.emplace(&clause, std::pair{receiver, id});
            } else {
                m_pendingResults[&clause] = id;
            }
            m_pendingResultVars.insert(id);
        }
        m_inMakeBlock = wasInMakeBlock;
        m_currentMakeType = previousMakeType;
        // Without the names a call site cannot place named arguments, and
        // lowering refused `router.launchOn(port: 4000)` for a function this
        // pass — not checkFunctionDef — registered.
        for (std::size_t i = explicitReceiver ? 1 : 0; i < clause.params.size(); ++i) {
            signature.paramNames.push_back(clause.params[i].name.value_or(""));
        }
        signature.clause = &clause;
        signature.declaredAt = clause.location;
        // Trailing defaults are optional from the start, not only once the
        // body has been checked: a top-level function calling
        // `t.string(:name, nullable: true)` is checked before the make block.
        std::size_t required = clause.params.size();
        while (required > 0 && clause.params[required - 1].defaultValue) {
            required--;
        }
        signature.requiredParams = required + (explicitReceiver ? 0 : 1);
        signature.makeModule = modulePath;
        signature.typeValueOwner = typeValueOwner(receiver);
        signature.receiverBounds = receiverBounds;
        generalizeTargetVariables(signature, receiver);
        auto& existing = m_receiverSignatures[function.name];
        // Another module's function of the same name is not this one: each
        // module's own calls find their own (kexhq/kex#1444, #1457).
        const bool duplicate =
            std::any_of(existing.begin(), existing.end(), [&](const Signature& other) {
                return sameFunction(other, signature) && other.makeModule == modulePath;
            });
        if (!duplicate) {
            existing.push_back(signature);
        }
        if (def.isServing && function.isSlot) {
            auto remote = remoteSlotSignature(signature, !function.isAsync);
            const bool remoteDuplicate =
                std::any_of(existing.begin(), existing.end(), [&](const Signature& other) {
                    return sameParameters(other, remote) && other.makeModule == modulePath;
                });
            if (!remoteDuplicate) {
                existing.push_back(std::move(remote));
            }
            if (function.isAsync) {
                addDelayed(existing, signature);
            }
        }
    };
    // What the block defines itself, by name and arity: a trait default it
    // would otherwise inherit stays the trait's (see below).
    std::set<std::string> overridden;
    for (const auto& item : def.body) {
        // One registration per signature the function declares: clauses folded
        // into one function may each type their parameters differently.
        const auto registerEach = [&](const ast::FunctionDef& function) {
            if (!function.clauses.empty()) {
                overridden.insert(
                    function.name + "/" + std::to_string(function.clauses[0].params.size()));
            }
            for (const auto* clause : ast::signatureClauses(function)) {
                preRegister(function, *clause);
            }
        };
        if (const auto* function = std::get_if<std::unique_ptr<ast::FunctionDef>>(&item)) {
            if (*function) {
                registerEach(**function);
            }
        } else if (const auto* visibility =
                       std::get_if<std::unique_ptr<ast::VisibilityBlock>>(&item);
                   visibility && *visibility) {
            for (const auto& visible : (*visibility)->items) {
                if (const auto* inner = std::get_if<std::unique_ptr<ast::FunctionDef>>(&visible)) {
                    if (*inner) {
                        registerEach(**inner);
                    }
                }
            }
        }
    }
    // A type implementing a trait has the trait's defaults as its own functions
    // (`make Coin, implement: Addable` gives Coin `twice`), unless the type
    // defines that name at that arity itself, in this block or another of its
    // blocks: `make String, implement: Monoid` (algebra.kex) inherits no
    // `repeat`, because string.kex's `make String` defines one. Registered for
    // this receiver like the block's own, so a call checked before either body
    // finds it, and recorded for the backends (inheritedDefaultsOf).
    const auto own = m_ownFunctionsByTarget.find(ownTargetKey(receiver));
    const auto ownsKey = [&](const std::string& key) {
        return overridden.contains(key) ||
               (own != m_ownFunctionsByTarget.end() && own->second.contains(key));
    };
    // A default known only by name (a trait of another unit): any arity of
    // the type's own counts.
    const auto ownsName = [&](const std::string& name) {
        const auto prefix = name + "/";
        const auto any = [&](const std::set<std::string>& keys) {
            const auto found = keys.lower_bound(prefix);
            return found != keys.end() && found->starts_with(prefix);
        };
        return any(overridden) || (own != m_ownFunctionsByTarget.end() && any(own->second));
    };
    auto& inheritedHere = m_inheritedDefaults[&def];
    std::set<std::string> inheritedKeys;
    std::set<std::string> inheritedNames;
    // Each trait claimed, then each one they build on that none names, with
    // the claim it comes from: a required trait takes the requiring one's
    // parameters, so a claim's arguments fill both.
    std::vector<std::pair<std::string, std::size_t>> claimedTraits;
    for (std::size_t claim = 0; claim < def.implements.size(); ++claim) {
        claimedTraits.emplace_back(
            resolveTraitReference(def.implements[claim], modulePath, nullptr), claim);
    }
    for (std::size_t written = 0, count = claimedTraits.size(); written < count; ++written) {
        const auto [identity, claim] = claimedTraits[written];
        for (const auto& required : m_traits.requiredClosure(identity)) {
            if (std::none_of(claimedTraits.begin(), claimedTraits.end(), [&](const auto& entry) {
                    return entry.first == required;
                })) {
                claimedTraits.emplace_back(required, claim);
            }
        }
    }
    for (const auto& [traitIdentity, claim] : claimedTraits) {
        // The trait's parameters as this claim fills them, read with the
        // target's letters: `make [X], implement: Enumerable<X>` makes the
        // defaults' `T` this list's `X`. Only those: a default's other letters
        // are its own, whatever the target names its letters. Read with the
        // target's, `groupBy(f: T -> K)` on `make Map<K, V>` took the map's
        // key for the group key, and `scores.groupBy { |k, v| v < 2 }` was
        // refused for not answering a String.
        std::unordered_map<std::string, TypePtr> letters;
        if (const auto* trait = m_traits.get(traitIdentity);
            trait && claim < def.implementArgs.size()) {
            const auto& args = def.implementArgs[claim];
            auto written = targetVars;
            for (std::size_t i = 0; i < args.size() && i < trait->paramNames.size(); ++i) {
                if (args[i]) {
                    letters[trait->paramNames[i]] = resolveTypeExpr(*args[i], written);
                }
            }
        }
        const auto inherit = [&](const std::string& function) {
            if (inheritedNames.insert(function).second) {
                inheritedHere.push_back({traitIdentity, function});
            }
        };
        const auto defaults = m_traitDefaults.find(traitIdentity);
        if (defaults == m_traitDefaults.end()) {
            // Declared in another unit: the defaults its implementors carry.
            if (const auto* trait = m_traits.get(traitIdentity)) {
                for (const auto& function : trait->defaultBodies) {
                    if (!ownsName(function)) {
                        inherit(function);
                    }
                }
            }
            continue;
        }
        std::set<std::string> fromThisTrait;
        for (const auto* inherited : defaults->second) {
            if (inherited->clauses.empty()) {
                continue;
            }
            const auto key = ownFunctionKey(*inherited);
            if (ownsKey(key) || inheritedKeys.contains(key)) {
                continue;
            }
            if (const auto declared =
                    m_traitDefaultDeclarations.find({traitIdentity, inherited->name});
                declared != m_traitDefaultDeclarations.end()) {
                // The declaration types the copy: its receiver, `F<A>`, is this
                // type, which binds `F` and `A` for the rest of it.
                const int varMark = m_nextTypeVar;
                auto declaredLetters = letters;
                auto declaredSignature = annotationToSignature(*declared->second, &declaredLetters);
                if (auto signature = declaredSignature
                                         ? atImplementingType(*declaredSignature, receiver)
                                         : std::nullopt) {
                    const auto applied = signature->params.front();
                    signature->name = inherited->name;
                    signature->isFoul = inherited->isFoul;
                    signature->clause = &inherited->clauses.front();
                    for (const auto& param : inherited->clauses.front().params) {
                        signature->paramNames.push_back(param.name.value_or(""));
                    }
                    signature->makeModule = modulePath;
                    signature->typeValueOwner = typeValueOwner(receiver);
                    signature->receiverBounds = receiverBounds;
                    // Its letters are each call's own.
                    generalizeSignature(*signature, varMark, nullptr, true);
                    // The declaration is this type's contract for it, as a `:>` of
                    // its own would be: checking the body does not retype it.
                    noteAnnotatedReceiver(inherited->name, applied, *signature, modulePath);
                    // In place of an untyped one an earlier pass registered.
                    auto& existing = m_receiverSignatures[inherited->name];
                    if (const auto same = std::find_if(
                            existing.begin(), existing.end(),
                            [&](const Signature& other) {
                                return sameFunction(other, *signature) &&
                                       other.makeModule == modulePath;
                            });
                        same != existing.end()) {
                        *same = std::move(*signature);
                    } else {
                        existing.push_back(std::move(*signature));
                    }
                }
            } else {
                for (const auto* clause : ast::signatureClauses(*inherited)) {
                    preRegister(*inherited, *clause, true, &letters);
                }
            }
            if (!inherited->clauses[0].body.empty()) {
                inherit(inherited->name);
            }
            fromThisTrait.insert(key);
        }
        inheritedKeys.insert(fromThisTrait.begin(), fromThisTrait.end());
    }
}

namespace {

// Where a function is declared, as its signatures record it: the first
// clause at the written name, each other at the clause. The provisional
// signatures a caller checked before the definition binds to carry it too,
// so tooling shows every call's declaration (kexhq/kex#1596).
auto declarationSite(const ast::FunctionDef& def, const ast::FunctionClause& clause)
    -> SourceLocation {
    return &clause == &def.clauses.front() && def.nameLocation.line > 0 ? def.nameLocation
                                                                        : clause.location;
}

// Every `make` block of `items` with the module path it is written in,
// nested modules and `private do` blocks included.
template <typename Items, typename Visit>
auto forEachMakeDef(const Items& items, const std::string& path, const Visit& visit) -> void {
    for (const auto& item : items) {
        std::visit(
            [&](const auto& node) {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, std::unique_ptr<ast::MakeDef>>) {
                    if (node) {
                        visit(*node, path);
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::ModuleDef>>) {
                    if (node) {
                        forEachMakeDef(node->body, ast::nestedModulePath(path, node->name), visit);
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::VisibilityBlock>>) {
                    // A `make` inside `private do ... end` is the module's too.
                    if (node) {
                        forEachMakeDef(node->items, path, visit);
                    }
                }
            },
            item);
    }
}

} // namespace

// Two passes: every block's own functions are known, by the type they are for,
// before any block decides which trait defaults it inherits (registerMakeSignature).
auto TypeChecker::registerMakeSignatures(const ast::Program& program) -> void {
    m_ownFunctionsByTarget.clear();
    m_inheritedDefaults.clear();
    m_inseparableOverloads.clear();
    m_rivalFunctions.clear();
    forEachMakeDef(program.items, "", [this](const ast::MakeDef& def, const std::string& path) {
        noteOwnFunctions(def, path);
    });
    forEachMakeDef(program.items, "", [this](const ast::MakeDef& def, const std::string& path) {
        registerMakeSignature(def, path);
    });
}

auto TypeChecker::registerExportsInModule(const ast::ModuleDef& mod, const std::string& parentPath)
    -> void {
    const auto path = ast::nestedModulePath(parentPath, mod.name);
    for (const auto& item : mod.body) {
        std::visit(
            [this, &path](const auto& node) {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, std::unique_ptr<ast::ExportDecl>>) {
                    if (!node) {
                        return;
                    }
                    std::string target = node->module.dotted();
                    const auto alias = node->alias.value_or(node->module.parts.back());
                    m_moduleReexports[path + "." + alias] = target;
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::ModuleDef>>) {
                    if (node) {
                        registerExportsInModule(*node, path);
                    }
                }
            },
            item);
    }
}

auto TypeChecker::registerExports(const ast::Program& program) -> void {
    for (const auto& item : program.items) {
        std::visit(
            [this](const auto& node) {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, std::unique_ptr<ast::ModuleDef>>) {
                    if (node) {
                        registerExportsInModule(*node, "");
                    }
                }
            },
            item);
    }
}

auto TypeChecker::preRegisterFunctionSigs(const ast::Program& program) -> void {
    std::function<void(const ast::ModuleDef&)> registerModule;
    registerModule = [&](const ast::ModuleDef& module) {
        const auto previousModule = m_currentModulePath;
        m_currentModulePath =
            previousModule.empty() || module.name.rfind(previousModule + ".", 0) == 0
                ? module.name
                : previousModule + "." + module.name;
        for (const auto& item : module.body) {
            std::visit(
                [&](const auto& member) {
                    using M = std::decay_t<decltype(member)>;
                    if constexpr (std::is_same_v<M, std::unique_ptr<ast::FunctionDef>>) {
                        if (member) {
                            preRegisterFunctionDef(*member);
                        }
                    } else if constexpr (std::is_same_v<M, std::unique_ptr<ast::ModuleDef>>) {
                        if (member) {
                            registerModule(*member);
                        }
                    } else if constexpr (std::is_same_v<M, std::unique_ptr<ast::VisibilityBlock>>) {
                        if (!member) {
                            return;
                        }
                        for (const auto& visible : member->items) {
                            if (auto* def =
                                    std::get_if<std::unique_ptr<ast::FunctionDef>>(&visible);
                                def && *def) {
                                if (!member->isPublic) {
                                    m_privateFreeFunctions.insert(
                                        m_currentModulePath + "\n" + (*def)->name);
                                }
                                preRegisterFunctionDef(**def);
                            }
                        }
                    }
                },
                item);
        }
        m_currentModulePath = previousModule;
    };
    for (const auto& item : program.items) {
        std::visit(
            [&](const auto& node) {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, std::unique_ptr<ast::FunctionDef>>) {
                    if (node) {
                        preRegisterFunctionDef(*node);
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::ModuleDef>>) {
                    if (node) {
                        registerModule(*node);
                    }
                }
            },
            item);
    }
}

auto TypeChecker::preRegisterFunctionDef(const ast::FunctionDef& def) -> void {
    // Skip make-block functions (they have an implicit `this` that mis-counts
    // arity in checkCall's UFCS desugaring, same exclusion as checkFunctionDef).
    if (m_inMakeBlock) {
        return;
    }
    // Skip annotation-declared functions — registerDeclaredSignatures already
    // populated m_userSignatures for these and checkFunctionDef will use the
    // annotation as ground truth.
    if (m_annotationDeclared.count(def.name)) {
        // An annotation supplies types, but only the definition supplies
        // parameter labels and defaults. Publish that shape before checking
        // any caller (including a main block preceding an imported module).
        const auto enrich = [&](std::vector<Signature>& signatures) {
            for (auto& signature : signatures) {
                for (const auto& clause : def.clauses) {
                    if (signature.params.size() != clause.params.size()) {
                        continue;
                    }
                    signature.paramNames.clear();
                    for (const auto& param : clause.params) {
                        signature.paramNames.push_back(param.name.value_or(""));
                    }
                    auto required = clause.params.size();
                    while (required > 0 && clause.params[required - 1].defaultValue) {
                        --required;
                    }
                    signature.requiredParams = required;
                    signature.clause = &clause;
                }
            }
        };
        if (auto scoped = m_scopedDeclaredSignatures.find(m_currentModulePath + "\n" + def.name);
            scoped != m_scopedDeclaredSignatures.end()) {
            enrich(scoped->second);
            auto qualified = m_userSignatures.find(
                m_currentModulePath.empty() ? def.name
                                            : kex::mangle::qualify(m_currentModulePath, def.name));
            if (qualified != m_userSignatures.end()) {
                enrich(qualified->second);
            }
        }
        // `m_annotationDeclared` is keyed by the bare name, so an annotation in
        // ANOTHER module (`Digest`'s `sha256 : String -> String`, merged in from
        // source) also skipped this module's unannotated `sha256` — and with it
        // the qualified `Tool::sha256` a call above the definition needs
        // (#103). File that key here; the bare-name set stays untouched.
        const auto qualified = kex::mangle::qualify(m_currentModulePath, def.name);
        if (!m_currentModulePath.empty() &&
            !m_scopedDeclaredSignatures.count(m_currentModulePath + "\n" + def.name) &&
            !m_qualifiedPublished.contains(qualified)) {
            for (const auto& clause : def.clauses) {
                std::unordered_map<std::string, TypePtr> genericVars;
                std::vector<TypePtr> paramTypes;
                for (const auto& param : clause.params) {
                    paramTypes.push_back(
                        param.type ? resolveTypeExpr(**param.type, genericVars) : freshTypeVar());
                }
                std::size_t required = clause.params.size();
                while (required > 0 && clause.params[required - 1].defaultValue) {
                    required--;
                }
                Signature signature{
                    def.name, std::move(paramTypes), freshTypeVar(), false, required};
                signature.clause = &clause;
                signature.declaredAt = declarationSite(def, clause);
                for (const auto& param : clause.params) {
                    signature.paramNames.push_back(param.name.value_or(""));
                }
                m_userSignatures[qualified].push_back(std::move(signature));
            }
        }
        return;
    }
    const auto previousImports = m_declarationImports;
    if (auto imports = m_functionImports.find(&def); imports != m_functionImports.end()) {
        m_declarationImports = imports->second;
    }
    // A name may be pre-registered more than once: clauses of one definition
    // share a def.name, but so do separate definitions that overload by arity
    // (common for module functions, e.g. `let f(a)` and `let f(a, b)`).
    // Skipping the name outright would leave every arity but the first
    // invisible to calls checked before the definitions themselves are, so
    // only arities already present are skipped.
    const auto hasArity = [](const std::vector<Signature>* signatures, size_t arity) {
        return signatures &&
               std::any_of(signatures->begin(), signatures->end(), [&](const Signature& signature) {
                   return signature.params.size() == arity;
               });
    };
    const auto signaturesAt = [&](const std::string& key) -> std::vector<Signature>* {
        auto found = m_userSignatures.find(key);
        return found == m_userSignatures.end() ? nullptr : &found->second;
    };

    // The result a caller checked BEFORE this definition sees. A declared
    // `-> T` is known already; a fresh variable in its place is shared by
    // every such caller, so the first one to use the result decides its type
    // for the rest: `Shop.items.reduce("") do |text, item| ... end` above a
    // `foul items -> [Item]` bound it to a String and typed `item` as Char.
    const auto provisionalOf = [&](const ast::FunctionClause& clause) {
        std::unordered_map<std::string, TypePtr> genericVars;
        std::vector<TypePtr> paramTypes;
        for (const auto& param : clause.params) {
            paramTypes.push_back(
                param.type ? resolveTypeExpr(**param.type, genericVars) : freshTypeVar());
        }
        std::size_t required = clause.params.size();
        while (required > 0 && clause.params[required - 1].defaultValue) {
            required--;
        }
        auto result = clause.returnAnnotation
                          ? resolveTypeExpr(**clause.returnAnnotation, genericVars)
                          : freshTypeVar();
        Signature signature{def.name, std::move(paramTypes), std::move(result), false, required};
        signature.declaringModule = m_currentModulePath;
        signature.clause = &clause;
        signature.declaredAt = declarationSite(def, clause);
        // A caller checked before the definition places named arguments by
        // these (#640: `register("/", hook: ~shout)`).
        for (const auto& param : clause.params) {
            signature.paramNames.push_back(param.name.value_or(""));
        }
        return signature;
    };
    // An arity already present is skipped: clauses of one definition share
    // it, and separate definitions overload by arity (`let f(a)` and
    // `let f(a, b)`). An annotated same-arity clause is kept beside an earlier
    // untyped one without mutating it: they may be genuine overloads, which
    // literal clauses consult narrowly while they are checked.
    // One signature per clause, shared by the bare and qualified entries, so
    // a caller of either binds the same provisional result.
    std::vector<std::optional<Signature>> made(def.clauses.size());
    const auto provisionalFor = [&](const std::vector<Signature>* existing) {
        std::vector<Signature> provisional;
        for (std::size_t i = 0; i < def.clauses.size(); i++) {
            const auto& clause = def.clauses[i];
            const bool annotated =
                std::any_of(clause.params.begin(), clause.params.end(), [](const auto& param) {
                    return bool(param.type);
                });
            if (hasArity(existing, clause.params.size()) && !annotated) {
                continue;
            }
            if (!made[i]) {
                made[i] = provisionalOf(clause);
            }
            provisional.push_back(*made[i]);
        }
        return provisional;
    };
    // A module function is reachable QUALIFIED before its definition is
    // checked. Without this, `Tey.Toolchain.sha256(path)` above the `sha256`
    // it names found no `Tey.Toolchain::sha256` yet, fell back to the bare
    // name, and resolved to `Digest.sha256` (#103). Not marked published, so
    // the definition's own check replaces these provisional signatures. Its
    // arities are its own: `Source.now` is not skipped because `Clock.now`
    // registered a bare `now` of the same arity first.
    if (!m_currentModulePath.empty()) {
        const auto qualified = kex::mangle::qualify(m_currentModulePath, def.name);
        if (!m_qualifiedPublished.contains(qualified)) {
            for (auto& signature : provisionalFor(signaturesAt(qualified))) {
                m_userSignatures[qualified].push_back(std::move(signature));
            }
        }
    }
    for (auto& signature : provisionalFor(signaturesAt(def.name))) {
        m_userSignatures[def.name].push_back(std::move(signature));
    }
    m_declarationImports = previousImports;
}

auto TypeChecker::uncoveredConstructors(
    const std::vector<CoverageArm>& arms, const TypePtr& subject)
    -> std::optional<std::pair<std::string, std::vector<std::string>>> {
    bool hasUnguardedCatchAll = false;
    std::set<std::string> covered;
    std::string adtName;
    bool inconclusive = false;

    // A sum type declared in a module (`Shades.Shade`) keeps its constructors
    // out of the bare-name owner map, so they are found through the type
    // being matched: `Tint(n)` against a `Shades.Shade` is its `Tint`,
    // however it is written. Dropping the `Light` arm of such a match was
    // accepted, and failed at run time with no matching clause (found by
    // `make fuzz-metamorphic`).
    std::string subjectAdt;
    if (subject) {
        if (const auto* named = std::get_if<NamedType>(&resolve(subject)->kind);
            named && m_adtVariants.contains(named->name)) {
            subjectAdt = named->name;
        }
    }
    const auto ownerOf = [&](const std::string& ctorName) -> std::optional<std::string> {
        if (!subjectAdt.empty()) {
            const auto& variants = m_adtVariants[subjectAdt];
            if (std::find(variants.begin(), variants.end(), ctorName) != variants.end()) {
                return subjectAdt;
            }
        }
        if (const auto it = m_adtOfConstructor.find(ctorName); it != m_adtOfConstructor.end()) {
            return it->second;
        }
        return std::nullopt;
    };

    for (const auto& arm : arms) {
        const auto* pat = arm.pattern;
        if (const auto* receiver = pat ? std::get_if<ast::ThisPattern>(&pat->kind) : nullptr) {
            pat = receiver->inner.get();
        }
        if (!pat || std::holds_alternative<ast::WildcardPattern>(pat->kind) ||
            std::holds_alternative<ast::VarPattern>(pat->kind)) {
            if (!arm.guarded) {
                hasUnguardedCatchAll = true;
            }
            continue;
        }
        std::string ctorName;
        if (!arm.strict && m_constantPatterns.contains(pat)) {
            continue; // compared like a literal
        }
        if (auto* ctor = std::get_if<ast::ConstructorPattern>(&pat->kind)) {
            ctorName = ctor->name;
        } else if (arm.strict) {
            return std::nullopt; // a kind of pattern this verdict cannot weigh
        } else {
            continue; // literal/list/tuple/record/range patterns don't drive ADT exhaustiveness
        }

        const auto owner = ownerOf(ctorName);
        if (!owner) {
            inconclusive = true; // unregistered constructor — can't prove the closed set
            continue;
        }
        if (adtName.empty()) {
            adtName = *owner;
        } else if (adtName != *owner) {
            inconclusive = true; // patterns span more than one ADT
        }
        if (!arm.guarded) {
            covered.insert(ctorName);
        }
    }

    if (hasUnguardedCatchAll || inconclusive || adtName.empty()) {
        return std::nullopt;
    }

    std::vector<std::string> missing;
    for (const auto& ctorName : m_adtVariants[adtName]) {
        if (!covered.count(ctorName)) {
            missing.push_back(ctorName);
        }
    }
    // Every constructor taken at the top; what their arguments take is
    // the matrix's to say (`Just(1)` beside `None` leaves `Just(2)`).
    if (missing.empty()) {
        return std::nullopt;
    }
    return std::pair{adtName, std::move(missing)};
}

namespace {
auto joinedCases(const std::vector<std::string>& cases) -> std::string {
    std::string list;
    for (size_t i = 0; i < cases.size(); i++) {
        if (i) {
            list += ", ";
        }
        list += cases[i];
    }
    return list;
}
} // namespace

auto TypeChecker::checkMatchExhaustiveness(
    const ast::MatchExpr& node, const TypePtr& subject, SourceLocation loc) -> bool {
    std::vector<CoverageArm> arms;
    for (const auto& clause : node.clauses) {
        const bool guarded = clause.guard && *clause.guard;
        for (const auto& pat : clause.patterns) {
            if (pat) {
                arms.push_back({pat.get(), guarded || comparesConstant(*pat)});
            }
        }
    }
    const auto uncovered = uncoveredConstructors(arms, subject);
    if (!uncovered) {
        return false;
    }
    const auto& [adtName, missing] = *uncovered;
    error(
        diag::Code::NonExhaustiveMatchOn, loc,
        {{"type", adtName}, {"cases", joinedCases(missing)}});
    if (const auto declared = m_adtDeclarations.find(adtName);
        declared != m_adtDeclarations.end()) {
        labelLast("", declared->second, "`" + adtName + "` is declared here");
    }
    return true;
}

// The clauses of a function are the arms of a match on its arguments, so a
// constructor no clause takes in some argument position is a value the
// function has no answer for: `let area(Circle(r))` alone, called with a
// `Square`, crashed on BEAM with `function_clause` and returned nothing on
// the walker (kexhq/kex#749). Each position is judged on its own, which is
// sound: a constructor missing from one column is missing whatever the
// other columns take. Only a definition that is the sole one of its name
// and arity in its scope is judged, since clauses written apart are
// separate definitions that overload one another.
auto TypeChecker::noteClauseCoverage(const ast::FunctionDef& def) -> void {
    // A trait's defaults have no one type whose cases to count.
    if ((m_inMakeBlock && !m_currentMakeType) || def.clauses.empty() || def.computedName) {
        return;
    }
    const auto arity = def.clauses.front().params.size();
    const ClauseCoverageKey key{
        m_currentModulePath, m_currentMakeType ? typeToString(m_currentMakeType) : std::string{},
        def.name, arity};
    if (!m_clauseCoverageSites[key]
             .emplace(def.location.file, def.location.line, def.location.column)
             .second) {
        return;
    }
    if (!std::all_of(def.clauses.begin(), def.clauses.end(), [&](const auto& clause) {
            return clause.params.size() == arity;
        })) {
        return;
    }
    // `let ^(2) -> Measure<Area>` beside `let ^(3) -> Measure<Volume>`: the
    // literal is the parameter's type, which every call is checked against, so
    // a value no clause takes is refused there (`3.meter ^ 4`).
    for (size_t pi = 0; pi < arity; ++pi) {
        if (std::all_of(def.clauses.begin(), def.clauses.end(), [&](const auto& clause) {
                return literalParameterType(clause, clause.params[pi]) != nullptr;
            })) {
            return;
        }
    }
    for (size_t pi = 0; pi < arity; ++pi) {
        std::vector<CoverageArm> arms;
        for (const auto& clause : def.clauses) {
            const auto& param = clause.params[pi];
            // A named parameter takes every value of its type, whether that
            // is written or not.
            arms.push_back({param.pattern ? param.pattern->get() : nullptr, false, true});
        }
        // The receiver, `@Paid(_)`, is matched against the type the `make` is for.
        const bool receiver = pi == 0 && takesReceiverPattern(def.clauses.front());
        if (auto uncovered = uncoveredConstructors(arms, receiver ? m_currentMakeType : nullptr)) {
            m_clauseCoverageGaps.push_back(
                {key, def.name, def.location, std::move(uncovered->first),
                 std::move(uncovered->second)});
            return;
        }
    }
    // Every constructor taken in each position on its own; what the
    // positions take together, and the shapes of a list or a literal, are
    // the matrix's to say once the parameters' types are known.
    m_clauseCoverageDefs.emplace_back(key, &def);
}

// The type a parameter takes where nothing but its clauses' literals says:
// `let word(0)`, `let word(1)` take Integers, and a `2` is a value no clause
// has. An atom is left open: clauses on `:ok` and `:error` name the tags
// their callers send, as a match on a message does.
auto TypeChecker::literalColumnType(const std::vector<CoverageRow>& arms, std::size_t column) const
    -> std::optional<TypePtr> {
    std::optional<TypePtr> taken;
    for (const auto& arm : arms) {
        const auto* pattern = arm.patterns[column];
        if (!pattern || std::holds_alternative<ast::WildcardPattern>(pattern->kind) ||
            std::holds_alternative<ast::VarPattern>(pattern->kind)) {
            continue;
        }
        const auto* literal = std::get_if<ast::LiteralPattern>(&pattern->kind);
        if (!literal) {
            return std::nullopt;
        }
        TypePtr type;
        switch (literal->literal.type) {
            case TokenType::Integer: type = Type::integer(); break;
            case TokenType::String: type = Type::string(); break;
            case TokenType::Char: type = Type::charT(); break;
            case TokenType::True:
            case TokenType::False: type = Type::boolean(); break;
            default: return std::nullopt;
        }
        if (taken && !typesEqual(*taken, type)) {
            return std::nullopt;
        }
        taken = type;
    }

    return taken;
}

auto TypeChecker::checkClauseCoverage() -> void {
    for (const auto& gap : m_clauseCoverageGaps) {
        if (m_clauseCoverageSites[gap.key].size() != 1) {
            continue;
        }
        error(
            diag::Code::NonExhaustiveClauses, gap.location,
            {{"name", gap.name}, {"type", gap.type}, {"cases", joinedCases(gap.missing)}});
        if (const auto declared = m_adtDeclarations.find(gap.type);
            declared != m_adtDeclarations.end()) {
            labelLast("", declared->second, "`" + gap.type + "` is declared here");
        }
    }
    // `let size([])` and `let size([_])` take no longer list, and
    // `let word(0)`, `let word(1)` no other number: such a call failed on
    // BEAM with `function_clause`.
    for (const auto& [key, def] : m_clauseCoverageDefs) {
        const auto types = m_clauseParamTypes.find(def);
        if (m_clauseCoverageSites[key].size() != 1 || types == m_clauseParamTypes.end()) {
            continue;
        }
        std::vector<CoverageRow> arms;
        for (const auto& clause : def->clauses) {
            CoverageRow row{{}, false};
            for (const auto& param : clause.params) {
                row.patterns.push_back(param.pattern ? param.pattern->get() : nullptr);
                row.guarded = row.guarded || (param.pattern && *param.pattern &&
                                              comparesConstant(**param.pattern));
            }
            arms.push_back(std::move(row));
        }
        std::vector<TypePtr> subjects;
        for (std::size_t column = 0; column < types->second.size(); ++column) {
            const auto type = resolvedThroughout(types->second[column]);
            subjects.push_back(
                isUndetermined(type) ? literalColumnType(arms, column).value_or(type) : type);
        }
        const auto missing = uncoveredCases(arms, subjects);
        if (missing.empty()) {
            continue;
        }
        std::string cases;
        for (const auto& row : missing) {
            cases += (cases.empty() ? "" : ", ") + def->name + "(" + row + ")";
        }
        error(diag::Code::UncoveredClauses, def->location, {{"name", def->name}, {"cases", cases}});
    }
    m_clauseCoverageGaps.clear();
    m_clauseCoverageDefs.clear();
    m_clauseParamTypes.clear();
    m_clauseCoverageSites.clear();
}

// A match over a union of types (`type Reply = String | Safe | Redirect`)
// must take each member: a record pattern binding every field it names
// (`Safe { html }`) or a type pattern (`s : String`) takes one whole. Any
// other kind of arm leaves the question to checkMatchExhaustiveness (see
// kexhq/kex#645). Dropping the `Redirect` arm was accepted, and failed at run
// time with no matching clause (found by `make fuzz-metamorphic`).
auto TypeChecker::blockParameterTypes(const ast::Expr& block) const -> std::vector<std::string> {
    const auto found = m_blockHints.find(&block);
    if (found == m_blockHints.end()) {
        return {};
    }
    auto params = found->second;
    if (params.size() == 1 && params[0]) {
        if (const auto* tuple = std::get_if<TupleType>(&resolve(params[0])->kind);
            tuple && tuple->elements.size() > 1) {
            params = tuple->elements;
        }
    }
    std::vector<std::string> types;
    for (const auto& param : params) {
        const auto type = param ? resolve(param) : nullptr;
        types.push_back(!type || isUndetermined(type) ? "" : typeToString(type));
    }
    return types;
}

auto TypeChecker::owedArms(const ast::MatchExpr& node, const TypePtr& subject)
    -> std::vector<OwedArm> {
    if (!subject || isUndetermined(resolve(subject))) {
        return {};
    }
    // `X?` is its own kind of type, matched by the prelude's `Optional` arms.
    auto adt = adtNameOfType(expandTypeAliases(resolve(subject)));
    auto members = unionMemberNames(subject);
    if (members.empty() && !adt.empty()) {
        members = m_adtVariants.at(adt);
    }
    if (members.empty()) {
        return {};
    }
    if (adt.empty()) {
        if (const auto* named =
                std::get_if<NamedType>(&expandTypeAliases(resolve(subject))->kind)) {
            adt = named->name;
        }
    }
    std::vector<bool> taken(members.size(), false);
    for (const auto& clause : node.clauses) {
        if (clause.guard && *clause.guard) {
            continue;
        }
        for (const auto& pattern : clause.patterns) {
            if (!pattern) {
                continue;
            }
            if (comparesConstant(*pattern)) {
                continue;
            }
            std::string constructor;
            if (const auto* written = std::get_if<ast::ConstructorPattern>(&pattern->kind)) {
                constructor = written->name;
            }
            if (!constructor.empty()) {
                for (std::size_t i = 0; i < members.size(); ++i) {
                    taken[i] = taken[i] || members[i] == constructor;
                }
                continue;
            }
            if (const auto takes = unionMembersTaken(*pattern, members, subject)) {
                for (std::size_t i = 0; i < members.size(); ++i) {
                    taken[i] = taken[i] || (*takes)[i];
                }
            }
        }
    }
    if (std::all_of(taken.begin(), taken.end(), [](bool whole) { return whole; })) {
        return {};
    }
    std::vector<OwedArm> owed;
    for (std::size_t i = 0; i < members.size(); ++i) {
        if (taken[i]) {
            continue;
        }
        const auto& member = members[i];
        // A union of bare names is registered as a sum type, so a record or
        // a primitive among them is listed as if a constructor: it is a type.
        const bool type = adt.empty() || isPrimitiveTypeName(member) ||
                          m_recordFields.contains(resolveRecordName(member));
        std::size_t arity = 0;
        if (!type) {
            bool found = false;
            if (const auto owners = m_constructorOwners.find(member);
                owners != m_constructorOwners.end()) {
                for (const auto& owner : owners->second) {
                    if (owner.adt == adt) {
                        arity = owner.arity;
                        found = true;
                        break;
                    }
                }
            }
            if (!found) {
                if (const auto known = m_constructorResult.find(member);
                    known != m_constructorResult.end() && known->second.adtName == adt) {
                    arity = known->second.slots.size();
                } else if (const auto counted = m_constructorArity.find(member);
                           counted != m_constructorArity.end()) {
                    arity = counted->second;
                }
            }
        }
        owed.push_back({member, arity, type});
    }
    return owed;
}

auto TypeChecker::unionMemberNames(const TypePtr& subject) -> std::vector<std::string> {
    const auto nameOf = [](const TypePtr& type) {
        const auto* named = std::get_if<NamedType>(&type->kind);
        return named && named->typeArgs.empty() ? named->name : typeToString(type);
    };
    // A union of bare names is registered as a sum type whose variants are
    // those names; a union with a qualified or compound member as an alias.
    std::vector<std::string> members;
    const auto shape = expandTypeAliases(resolve(subject));
    if (const auto* either = std::get_if<UnionType>(&shape->kind)) {
        for (const auto& member : either->members) {
            members.push_back(nameOf(resolve(member)));
        }
    } else if (const auto* named = std::get_if<NamedType>(&shape->kind)) {
        if (const auto variants = m_adtVariants.find(named->name);
            variants != m_adtVariants.end()) {
            members = variants->second;
        }
    }
    return members;
}

auto TypeChecker::noteFormOnlyTypePattern(const ast::Pattern& pattern, const TypePtr& subject)
    -> void {
    // A list, map or tuple type pattern that takes every member of its
    // subject's union with that form whole: a value of the subject with that
    // form IS one, so the run time asks only the form. `items: [JSON.Value]`
    // on a JSON.Value tested every element, all the way down.
    const auto* typed = std::get_if<ast::TypePattern>(&pattern.kind);
    if (!typed || !typed->type || !subject) {
        return;
    }
    const auto shape = expandTypeAliases(resolve(subject));
    const auto* union_ = std::get_if<UnionType>(&shape->kind);
    if (!union_) {
        return;
    }
    std::unordered_map<std::string, TypePtr> noGenerics;
    const auto type = resolve(resolveTypeExpr(*typed->type, noGenerics));
    if (!std::holds_alternative<ListType>(type->kind) &&
        !std::holds_alternative<MapType>(type->kind) &&
        !std::holds_alternative<TupleType>(type->kind)) {
        return;
    }
    bool sameForm = false;
    for (const auto& written : union_->members) {
        const auto member = resolve(written);
        if (member->kind.index() != type->kind.index()) {
            continue;
        }
        if (!argMatchesParam(member, type)) {
            return;
        }
        sameForm = true;
    }
    if (sameForm) {
        m_formOnlyTypePatterns.insert(&pattern);
    }
}

auto TypeChecker::unionMembersTaken(
    const ast::Pattern& pattern, const std::vector<std::string>& members, const TypePtr& subject)
    -> std::optional<std::vector<bool>> {
    std::vector<bool> taken(members.size(), false);
    const auto& kind = pattern.kind;
    if (std::holds_alternative<ast::WildcardPattern>(kind) ||
        std::holds_alternative<ast::VarPattern>(kind)) {
        std::fill(taken.begin(), taken.end(), true);
        return taken;
    }
    const auto take = [&](const std::string& written) {
        for (std::size_t i = 0; i < members.size(); ++i) {
            if (members[i] == written || members[i].ends_with("." + written) ||
                written.ends_with("." + members[i])) {
                taken[i] = true;
            }
        }
    };
    const auto takesWhole = [](const ast::FieldPattern& field) {
        if (!field.pattern || !*field.pattern) {
            return true;
        }
        const auto& fieldKind = (**field.pattern).kind;
        return std::holds_alternative<ast::VarPattern>(fieldKind) ||
               std::holds_alternative<ast::WildcardPattern>(fieldKind);
    };
    if (const auto* typed = std::get_if<ast::TypePattern>(&kind); typed && typed->type) {
        std::unordered_map<std::string, TypePtr> noGenerics;
        const auto type = resolve(resolveTypeExpr(*typed->type, noGenerics));
        // A union's members by their types: a structural one through an alias
        // (`[JSON.Value]` for the member `[Value]` of a recursive alias) is the
        // same type spelled otherwise.
        if (const auto shape = subject ? expandTypeAliases(resolve(subject)) : nullptr;
            shape && std::holds_alternative<UnionType>(shape->kind)) {
            const auto& union_ = std::get<UnionType>(shape->kind);
            if (union_.members.size() == members.size()) {
                for (std::size_t i = 0; i < members.size(); ++i) {
                    taken[i] = argMatchesParam(resolve(union_.members[i]), type);
                }
            }
        }
        const auto* named = std::get_if<NamedType>(&type->kind);
        take(named && named->typeArgs.empty() ? named->name : typeToString(type));
        return taken;
    }
    if (const auto* record = std::get_if<ast::RecordPattern>(&kind);
        record && !record->typeName.empty()) {
        if (std::all_of(record->fields.begin(), record->fields.end(), takesWhole)) {
            take(record->typeName);
        }
        return taken;
    }
    if (std::holds_alternative<ast::LiteralPattern>(kind)) {
        return taken; // a literal takes one value, no member whole
    }
    // A constructor, a structural record, a list, a tuple: which members it
    // takes is not known here.
    return std::nullopt;
}

auto TypeChecker::checkUnionCoverage(
    const ast::MatchExpr& node, const TypePtr& subject, SourceLocation loc) -> bool {
    const auto members = unionMemberNames(subject);
    if (members.size() < 2) {
        return false;
    }
    std::vector<bool> covered(members.size(), false);
    for (const auto& clause : node.clauses) {
        if (clause.guard && *clause.guard) {
            continue;
        }
        for (const auto& pattern : clause.patterns) {
            if (!pattern) {
                continue;
            }
            const auto& kind = pattern->kind;
            if (std::holds_alternative<ast::WildcardPattern>(kind) ||
                std::holds_alternative<ast::VarPattern>(kind)) {
                return false;
            }
            const auto taken = unionMembersTaken(*pattern, members, subject);
            if (!taken) {
                return false;
            }
            for (std::size_t i = 0; i < members.size(); ++i) {
                covered[i] = covered[i] || (*taken)[i];
            }
        }
    }
    std::string missing;
    for (std::size_t i = 0; i < members.size(); ++i) {
        if (!covered[i]) {
            missing += (missing.empty() ? "" : ", ") + members[i];
        }
    }
    if (!missing.empty()) {
        error(
            diag::Code::NonExhaustiveMatchOn, loc,
            {{"type", typeToString(subject)}, {"cases", missing}});
    }
    return true;
}

// A match on a single type whose unguarded arms are all type patterns, none
// taking that type: no value of the subject reaches an arm. `match 2.pow(-2)`
// (a Rational, the exponent being a literal) with only `i: Integer`, or
// `match "s"` with `n: Integer`, checked clean and failed at run time with no
// matching clause (kexhq/kex#1159). A union's members are checkUnionCoverage's;
// an open subject (a type variable, `Any`) and a trait's values may be any of
// several types, so the arms narrow rather than miss. Any other kind of arm
// leaves the verdict to the other checks.
auto TypeChecker::checkTypePatternCoverage(
    const ast::MatchExpr& node, const TypePtr& subject, SourceLocation loc) -> bool {
    const auto shape = expandTypeAliases(resolve(subject));
    if (!isFullyConcrete(shape) || std::holds_alternative<UnionType>(shape->kind) ||
        std::holds_alternative<NeverType>(shape->kind)) {
        return false;
    }
    if (const auto* named = std::get_if<NamedType>(&shape->kind);
        named && m_traits.get(named->name)) {
        return false;
    }
    bool anyArm = false;
    for (const auto& clause : node.clauses) {
        if (clause.guard && *clause.guard) {
            continue;
        }
        for (const auto& pattern : clause.patterns) {
            const auto* typed = pattern ? std::get_if<ast::TypePattern>(&pattern->kind) : nullptr;
            if (!typed || !typed->type) {
                return false;
            }
            std::unordered_map<std::string, TypePtr> noGenerics;
            if (argMatchesParam(shape, resolve(resolveTypeExpr(*typed->type, noGenerics)))) {
                return false;
            }
            anyArm = true;
        }
    }
    if (!anyArm) {
        return false;
    }
    error(
        diag::Code::NonExhaustiveMatchOn, loc,
        {{"type", typeToString(subject)}, {"cases", typeToString(shape)}});
    return true;
}

// The values a match's unguarded arms leave unmatched, through nested
// patterns: a tuple's, a list's, a constructor's arguments, a literal, a
// named record (exhaustiveness.hxx). checkMatchExhaustiveness answers for
// the top-level constructors of one sum type; this one for everything it
// had no verdict on (kexhq/kex#645). A type or range pattern leaves the
// question open, as does a constructor the checker has no siblings for.
auto TypeChecker::checkPatternMatrix(
    const ast::MatchExpr& node, const TypePtr& subject, SourceLocation loc) -> void {
    // Whatever the value, arms that are all guarded may all refuse it.
    if (!node.clauses.empty() &&
        std::all_of(node.clauses.begin(), node.clauses.end(), [](const auto& clause) {
            return clause.guard && *clause.guard;
        })) {
        error(diag::Code::MatchArmsAllGuarded, loc);
        return;
    }
    std::vector<CoverageRow> arms;
    for (const auto& clause : node.clauses) {
        const bool guarded = clause.guard && *clause.guard;
        for (const auto& pattern : clause.patterns) {
            if (pattern) {
                arms.push_back({{pattern.get()}, guarded || comparesConstant(*pattern)});
            }
        }
    }
    const auto missing = uncoveredCases(arms, {subject});
    if (missing.empty()) {
        return;
    }
    std::string list;
    for (const auto& row : missing) {
        list += (list.empty() ? "" : ", ") + row;
    }
    error(diag::Code::NonExhaustiveMatch, loc, {{"cases", list}});
}

auto TypeChecker::uncoveredCases(
    const std::vector<CoverageRow>& arms, const std::vector<TypePtr>& subjects)
    -> std::vector<std::string> {
    using exhaustiveness::Space;
    // A String matched by list patterns is its characters: `""` is the empty
    // list there, and `"hi"` two characters. Asked of each column in turn.
    bool characterLists = false;
    const std::string tuple = "(,";
    const std::string empty = "[]";
    const std::string cons = "::";
    const std::string record = "rec:";
    const std::string literal = "lit:";
    const std::string range = "..";
    const std::string yes = "true";
    const std::string no = "false";
    // A named record's fields, in one order for every pattern of it.
    const auto fieldsOf = [&](const std::string& name) -> std::optional<std::vector<std::string>> {
        const auto found = m_recordFields.find(resolveRecordName(name));
        if (found == m_recordFields.end()) {
            return std::nullopt;
        }
        std::vector<std::string> fields;
        for (const auto& [field, _] : found->second) {
            fields.push_back(field);
        }
        std::sort(fields.begin(), fields.end());
        return fields;
    };
    // The sum type a constructor pattern names, and its arity (unknown: npos).
    // A type declared in a module keeps its constructors out of the bare-name
    // tables, so they are found through the module, as the pattern's own check
    // finds them: without this, a nested `Error(OpenFailed(_, r))` on
    // `FS.FileError` gave up on the whole match and let a missing arm through.
    // `args` picks between a bare-name owner and a module's one of another
    // arity: under `using FS`, `ReadFailed(_, r)` is FS.FileError's, not the
    // top-level `ReadError`'s nullary `ReadFailed`.
    constexpr auto unknownArity = std::string::npos;
    std::unordered_map<std::string, std::pair<std::string, std::size_t>> moduleOwned;
    // The owner a module gives the name: written qualified, or bare where the
    // module is this one, encloses it, or a `using` brings the name in.
    const auto moduleOwnerOf =
        [&](const std::string& name) -> std::optional<std::pair<std::string, std::size_t>> {
        if (const auto dot = name.rfind('.'); dot != std::string::npos) {
            const auto module = m_moduleConstructors.find(name.substr(0, dot));
            if (module == m_moduleConstructors.end()) {
                return std::nullopt;
            }
            const auto found = module->second.find(name.substr(dot + 1));
            if (found == module->second.end()) {
                return std::nullopt;
            }
            return std::pair{found->second.typeName, found->second.arity};
        }
        if (const auto* owner = scopedConstructorOwner(name)) {
            return std::pair{owner->adt, owner->arity};
        }
        std::optional<std::pair<std::string, std::size_t>> chosen;
        for (const auto& [module, constructors] : m_moduleConstructors) {
            const auto found = constructors.find(name);
            if (found == constructors.end()) {
                continue;
            }
            const bool visible = m_currentModulePath == module ||
                                 m_currentModulePath.starts_with(module + ".") ||
                                 moduleMemberImported(module, name, true);
            if (!visible) {
                continue;
            }
            if (chosen && chosen->first != found->second.typeName) {
                return std::nullopt;
            }
            chosen = std::pair{found->second.typeName, found->second.arity};
        }
        return chosen;
    };
    const auto ownerOf =
        [&](const std::string& name,
            std::size_t args) -> std::optional<std::pair<std::string, std::size_t>> {
        const auto adt = m_adtOfConstructor.find(name);
        if (adt == m_adtOfConstructor.end()) {
            return moduleOwnerOf(name);
        }
        const auto arity = m_constructorArity.find(name);
        const auto known = arity == m_constructorArity.end() ? unknownArity : arity->second;
        if (args == unknownArity || known == unknownArity || known == args) {
            return std::pair{adt->second, known};
        }
        // Another arity: a module's constructor of this name may fit.
        auto scoped = moduleOwnerOf(name);
        if (scoped && scoped->second == args) {
            return scoped;
        }
        return std::nullopt;
    };
    // An arm's own `{ name: "root" }`, its type left to the subject's: set
    // for each arm below when the subject is one record type, so the arm is
    // read as that record's. A pattern nested in it names no subject.
    const ast::Pattern* armStructuralRecord = nullptr;
    std::string armRecordName;
    // A type pattern nested in a tuple or a constructor (`(a : Integer, b)`)
    // takes one member of the union its place holds: the members are the
    // siblings, as a sum type's variants are, so a dropped arm is a member
    // missing (kexhq/kex#1171). Each union, by its members, and the member
    // each pattern takes, as `typed` + union index + ":" + member index.
    const std::string typed = "type:";
    std::vector<std::vector<TypePtr>> unions;
    const auto unionIndex = [&](const std::vector<TypePtr>& members) -> std::size_t {
        for (std::size_t i = 0; i < unions.size(); ++i) {
            if (unions[i].size() == members.size() &&
                std::equal(members.begin(), members.end(), unions[i].begin(), typesEqual)) {
                return i;
            }
        }
        unions.push_back(members);
        return unions.size() - 1;
    };
    // What a type pattern on a place of type `expected` covers: all of it
    // (a wildcard), one member of its union, or nothing the matrix can say.
    const auto typePatternSpace = [&](const ast::TypePattern& pattern,
                                      const TypePtr& expected) -> std::optional<Space> {
        if (!expected || !pattern.type) {
            return std::nullopt;
        }
        const auto place = expandTypeAliases(resolve(expected));
        if (!isFullyConcrete(place)) {
            return std::nullopt;
        }
        std::unordered_map<std::string, TypePtr> noGenerics;
        const auto taken = resolve(resolveTypeExpr(*pattern.type, noGenerics));
        if (argMatchesParam(place, taken)) {
            return Space{};
        }
        const auto* both = std::get_if<UnionType>(&place->kind);
        if (!both) {
            return std::nullopt;
        }
        std::optional<std::size_t> member;
        for (std::size_t i = 0; i < both->members.size(); ++i) {
            if (argMatchesParam(both->members[i], taken)) {
                if (member) {
                    return std::nullopt; // several members: no one constructor
                }
                member = i;
            }
        }
        if (!member) {
            return std::nullopt;
        }
        return Space{
            typed + std::to_string(unionIndex(both->members)) + ":" + std::to_string(*member), {}};
    };
    // The type each part of a place holds, where it is known: a tuple's
    // elements, a constructor's declared payloads.
    const auto tupleElement = [&](const TypePtr& expected, std::size_t size,
                                  std::size_t i) -> TypePtr {
        if (!expected) {
            return nullptr;
        }
        const auto place = expandTypeAliases(resolve(expected));
        const auto* tupleType = std::get_if<TupleType>(&place->kind);
        return tupleType && tupleType->elements.size() == size ? tupleType->elements[i] : nullptr;
    };
    std::function<std::optional<Space>(const ast::Pattern&, const TypePtr&)> spaceOf =
        [&](const ast::Pattern& pattern, const TypePtr& expected) -> std::optional<Space> {
        return std::visit(
            [&](const auto& kind) -> std::optional<Space> {
                using T = std::decay_t<decltype(kind)>;
                if constexpr (
                    std::is_same_v<T, ast::WildcardPattern> || std::is_same_v<T, ast::VarPattern>) {
                    return Space{};
                } else if constexpr (std::is_same_v<T, ast::ThisPattern>) {
                    return kind.inner ? spaceOf(*kind.inner, expected)
                                      : std::optional<Space>{Space{}};
                } else if constexpr (std::is_same_v<T, ast::LiteralPattern>) {
                    const auto& token = kind.literal;
                    if (token.type == TokenType::True) {
                        return Space{yes, {}};
                    }
                    if (token.type == TokenType::False) {
                        return Space{no, {}};
                    }
                    if (characterLists && token.type == TokenType::String) {
                        Space chars{empty, {}};
                        for (auto c = token.value.rbegin(); c != token.value.rend(); ++c) {
                            chars = Space{
                                cons, {Space{literal + std::string(1, *c), {}}, std::move(chars)}};
                        }
                        return chars;
                    }
                    return Space{literal + token.value, {}};
                } else if constexpr (std::is_same_v<T, ast::ConstructorPattern>) {
                    // The checker's answer first: the pattern's own check
                    // resolved it against the matched type. Inside a module, a
                    // bare `Crashed(why)` on the module's own `Failure` is that
                    // type's, not the prelude's StopCause.Crashed the bare-name
                    // table holds (kexhq/kex#1602).
                    std::optional<std::pair<std::string, std::size_t>> owner;
                    if (const auto matched = m_patternConstructors.find(&pattern);
                        matched != m_patternConstructors.end()) {
                        owner = std::pair{
                            matched->second,
                            constructorArityOf(matched->second, kind.name).value_or(unknownArity)};
                    } else {
                        owner = ownerOf(
                            kind.module.empty() ? kind.name : kind.module + "." + kind.name,
                            kind.args.size());
                    }
                    if (!owner ||
                        (owner->second != unknownArity && owner->second != kind.args.size())) {
                        return std::nullopt;
                    }
                    // Named bare, as the type lists its variants, with the type
                    // it resolved to kept for the siblings: `Store.Failed(p, c)`
                    // is Store.Outcome's even beside a top-level `Failed(why)`.
                    const auto [known, fresh] = moduleOwned.try_emplace(kind.name, *owner);
                    if (!fresh && known->second.first != owner->first) {
                        return std::nullopt;
                    }
                    Space space{kind.name, {}};
                    // The payloads as declared, where they name no type parameter.
                    const ConstructorResult* declared = nullptr;
                    if (const auto found = m_constructorResult.find(kind.name);
                        found != m_constructorResult.end() &&
                        found->second.adtName == owner->first &&
                        found->second.payloadTypes.size() == kind.args.size()) {
                        declared = &found->second;
                    }
                    for (std::size_t i = 0; i < kind.args.size(); ++i) {
                        const auto& argument = kind.args[i];
                        TypePtr payload;
                        if (declared && i < declared->slots.size() && declared->slots[i] < 0) {
                            payload = declaredPayload(*declared, i);
                        }
                        auto inner =
                            argument ? spaceOf(*argument, payload) : std::optional<Space>{Space{}};
                        if (!inner) {
                            return std::nullopt;
                        }
                        space.arguments.push_back(std::move(*inner));
                    }
                    return space;
                } else if constexpr (std::is_same_v<T, ast::TuplePattern>) {
                    Space space{tuple + std::to_string(kind.elements.size()), {}};
                    for (std::size_t i = 0; i < kind.elements.size(); ++i) {
                        const auto& element = kind.elements[i];
                        auto inner =
                            element
                                ? spaceOf(*element, tupleElement(expected, kind.elements.size(), i))
                                : std::optional<Space>{Space{}};
                        if (!inner) {
                            return std::nullopt;
                        }
                        space.arguments.push_back(std::move(*inner));
                    }
                    return space;
                } else if constexpr (std::is_same_v<T, ast::ListPattern>) {
                    // `[a, b | t]` is a head and a tail twice over; `[a, b]`
                    // ends in the empty list.
                    std::optional<Space> tail = Space{empty, {}};
                    if (kind.rest) {
                        tail = *kind.rest ? spaceOf(**kind.rest, nullptr)
                                          : std::optional<Space>{Space{}};
                    }
                    if (!tail) {
                        return std::nullopt;
                    }
                    for (auto element = kind.elements.rbegin(); element != kind.elements.rend();
                         ++element) {
                        auto head =
                            *element ? spaceOf(**element, nullptr) : std::optional<Space>{Space{}};
                        if (!head) {
                            return std::nullopt;
                        }
                        tail = Space{cons, {std::move(*head), std::move(*tail)}};
                    }
                    return tail;
                } else if constexpr (std::is_same_v<T, ast::RecordPattern>) {
                    const auto& typeName = kind.typeName.empty() && &pattern == armStructuralRecord
                                               ? armRecordName
                                               : kind.typeName;
                    const auto fields = typeName.empty() ? std::nullopt : fieldsOf(typeName);
                    if (!fields) {
                        return std::nullopt;
                    }
                    Space space{record + typeName, std::vector<Space>(fields->size())};
                    for (const auto& field : kind.fields) {
                        const auto at = std::find(fields->begin(), fields->end(), field.name);
                        if (at == fields->end()) {
                            return std::nullopt;
                        }
                        if (!field.pattern || !*field.pattern) {
                            continue;
                        }
                        auto inner = spaceOf(**field.pattern, nullptr);
                        if (!inner) {
                            return std::nullopt;
                        }
                        space.arguments[static_cast<std::size_t>(at - fields->begin())] =
                            std::move(*inner);
                    }
                    return space;
                } else if constexpr (std::is_same_v<T, ast::RangePattern>) {
                    // A range pattern takes a Range apart into its bounds, as a
                    // constructor of two arguments: `(x..y)` covers every
                    // range, `('a'..'z')` that one only, so arms of literal
                    // ranges alone still owe a fallback (one dropped ran into
                    // "no matching clause").
                    Space space{range, {}};
                    for (const auto* side : {&kind.start, &kind.end}) {
                        auto inner =
                            *side ? spaceOf(**side, nullptr) : std::optional<Space>{Space{}};
                        if (!inner) {
                            return std::nullopt;
                        }
                        space.arguments.push_back(std::move(*inner));
                    }
                    return space;
                } else if constexpr (std::is_same_v<T, ast::TypePattern>) {
                    return typePatternSpace(kind, expected);
                } else {
                    return std::nullopt;
                }
            },
            pattern.kind);
    };

    std::vector<std::vector<Space>> rows(arms.size());
    for (std::size_t column = 0; column < subjects.size(); ++column) {
        const auto& subject = subjects[column];
        // A value the checker knows nothing of proves nothing missing: its
        // arms may be the cases it can take (`(:updated, n)`, `(:error, reason)`).
        const bool undetermined = !subject || isUndetermined(resolve(subject));
        characterLists = std::any_of(arms.begin(), arms.end(), [&](const CoverageRow& arm) {
            const auto* pattern = arm.patterns[column];
            return pattern && std::holds_alternative<ast::ListPattern>(pattern->kind);
        });
        // A map is never taken whole by `{ k }`: `match` does not destructure
        // a map (spec/record_pattern_anonymous.kex), and one can lack the key.
        // Such an arm covers what a literal does, so a fallback is still owed.
        const bool mapSubject =
            !undetermined && std::holds_alternative<MapType>(resolve(subject)->kind);
        // A named record pattern asserts the record's type, so `Pt { x }` takes
        // no `Qt` even where the two share their fields
        // (spec/named_record_pattern.kex). Against a subject of one record type,
        // a pattern naming another covers what a literal does, and a fallback is
        // still owed. Dropping the `_` beside such an arm was accepted, and failed
        // at run time with no matching clause (found by `make fuzz-metamorphic`).
        std::string subjectRecord;
        if (const auto* named =
                undetermined ? nullptr : std::get_if<NamedType>(&resolve(subject)->kind)) {
            if (const auto name = resolveRecordName(named->name); m_recordFields.contains(name)) {
                subjectRecord = name;
            }
        }
        // On a number or a Char a range pattern asks whether the value is within
        // its bounds (kexhq/kex#880): it covers what a literal does, so the
        // value missing is `_`, not a Range `(_.._)`.
        const auto resolvedSubject = undetermined ? nullptr : resolve(subject);
        const auto* primitiveSubject =
            resolvedSubject ? std::get_if<PrimitiveType>(&resolvedSubject->kind) : nullptr;
        const bool scalarSubject =
            (primitiveSubject && primitiveSubject->kind == PrimitiveType::Char) ||
            (resolvedSubject && isNumericType(resolvedSubject));
        for (std::size_t at = 0; at < arms.size(); ++at) {
            const auto* pattern = arms[at].patterns[column];
            if (arms[at].guarded) {
                continue;
            }
            // A parameter written as a name takes everything.
            if (!pattern) {
                rows[at].push_back(Space{});
                continue;
            }
            if (scalarSubject && std::holds_alternative<ast::RangePattern>(pattern->kind)) {
                rows[at].push_back(Space{literal + "..", {}});
                continue;
            }
            if (const auto* structural = std::get_if<ast::RecordPattern>(&pattern->kind);
                mapSubject && structural && structural->typeName.empty()) {
                rows[at].push_back(Space{literal + "{}", {}});
                continue;
            }
            if (const auto* named = std::get_if<ast::RecordPattern>(&pattern->kind);
                named && !subjectRecord.empty() && !named->typeName.empty() &&
                resolveRecordName(named->typeName) != subjectRecord) {
                rows[at].push_back(Space{literal + named->typeName + "{}", {}});
                continue;
            }
            if (const auto* structural = std::get_if<ast::RecordPattern>(&pattern->kind);
                structural && structural->typeName.empty() && !subjectRecord.empty()) {
                armStructuralRecord = pattern;
                armRecordName = subjectRecord;
            }
            auto space = spaceOf(*pattern, subject);
            if (!space || (undetermined && !space->constructor.empty())) {
                return {};
            }
            rows[at].push_back(std::move(*space));
        }
    }
    std::erase_if(rows, [&](const auto& row) { return row.size() != subjects.size(); });
    if (rows.empty()) {
        // Arms that only compare with constants: any value may be left.
        return arms.empty() ? std::vector<std::string>{} : std::vector<std::string>{"_"};
    }

    const exhaustiveness::Siblings siblings = [&](const std::string& constructor)
        -> std::optional<std::vector<std::pair<std::string, std::size_t>>> {
        if (constructor == yes || constructor == no) {
            return std::vector<std::pair<std::string, std::size_t>>{{yes, 0}, {no, 0}};
        }
        if (constructor == empty || constructor == cons) {
            return std::vector<std::pair<std::string, std::size_t>>{{empty, 0}, {cons, 2}};
        }
        if (constructor.starts_with(tuple)) {
            return std::vector<std::pair<std::string, std::size_t>>{
                {constructor, std::stoul(constructor.substr(tuple.size()))}};
        }
        if (constructor == range) {
            return std::vector<std::pair<std::string, std::size_t>>{{range, 2}};
        }
        if (constructor.starts_with(record)) {
            const auto fields = fieldsOf(constructor.substr(record.size()));
            if (!fields) {
                return std::nullopt;
            }
            return std::vector<std::pair<std::string, std::size_t>>{{constructor, fields->size()}};
        }
        if (constructor.starts_with(literal)) {
            return std::nullopt;
        }
        if (constructor.starts_with(typed)) {
            const auto at = std::stoul(constructor.substr(typed.size()));
            std::vector<std::pair<std::string, std::size_t>> all;
            for (std::size_t i = 0; i < unions[at].size(); ++i) {
                all.emplace_back(typed + std::to_string(at) + ":" + std::to_string(i), 0);
            }
            return all;
        }
        // The type the patterns resolved the name to (spaceOf records it).
        std::string typeName;
        if (const auto owned = moduleOwned.find(constructor); owned != moduleOwned.end()) {
            typeName = owned->second.first;
        } else if (const auto adt = m_adtOfConstructor.find(constructor);
                   adt != m_adtOfConstructor.end()) {
            typeName = adt->second;
        } else {
            return std::nullopt;
        }
        const auto variants = m_adtVariants.find(typeName);
        if (variants == m_adtVariants.end()) {
            return std::nullopt;
        }
        std::vector<std::pair<std::string, std::size_t>> all;
        if (const auto dot = typeName.rfind('.'); dot != std::string::npos) {
            // A module's type: its variants' arities are kept with the module.
            for (const auto& variant : variants->second) {
                const auto owner = ownerOf(typeName.substr(0, dot) + "." + variant, unknownArity);
                if (!owner || owner->first != typeName) {
                    return std::nullopt;
                }
                all.emplace_back(variant, owner->second);
            }
            return all;
        }
        for (const auto& variant : variants->second) {
            const auto arity = m_constructorArity.find(variant);
            all.emplace_back(variant, arity == m_constructorArity.end() ? 0 : arity->second);
        }
        return all;
    };
    const auto missing = exhaustiveness::uncovered(rows, subjects.size(), siblings, 4);

    std::function<std::string(const Space&)> shown = [&](const Space& space) -> std::string {
        const auto joined = [&](const std::vector<Space>& parts) {
            std::string out;
            for (const auto& part : parts) {
                out += (out.empty() ? "" : ", ") + shown(part);
            }
            return out;
        };
        if (space.constructor.empty()) {
            return "_";
        }
        if (space.constructor.starts_with(tuple)) {
            return "(" + joined(space.arguments) + ")";
        }
        if (space.constructor.starts_with(typed)) {
            const auto rest = space.constructor.substr(typed.size());
            const auto colon = rest.find(':');
            const auto& members = unions[std::stoul(rest.substr(0, colon))];
            return "_ : " + typeToString(members[std::stoul(rest.substr(colon + 1))]);
        }
        if (space.constructor == range && space.arguments.size() == 2) {
            return "(" + shown(space.arguments[0]) + ".." + shown(space.arguments[1]) + ")";
        }
        if (space.constructor == empty) {
            return "[]";
        }
        if (space.constructor == cons) {
            // A run of heads, then the tail it ends in.
            std::vector<Space> heads;
            const Space* tail = &space;
            while (tail->constructor == cons) {
                heads.push_back(tail->arguments[0]);
                tail = &tail->arguments[1];
            }
            if (tail->constructor == empty) {
                return "[" + joined(heads) + "]";
            }
            return "[" + joined(heads) + " | " + shown(*tail) + "]";
        }
        if (space.constructor.starts_with(record)) {
            const auto name = space.constructor.substr(record.size());
            const auto fields = fieldsOf(name).value_or(std::vector<std::string>{});
            std::string out;
            for (std::size_t i = 0; i < space.arguments.size() && i < fields.size(); ++i) {
                if (!space.arguments[i].constructor.empty()) {
                    out += (out.empty() ? "" : ", ") + fields[i] + ": " + shown(space.arguments[i]);
                }
            }
            return name + " { " + out + (out.empty() ? "" : " ") + "}";
        }
        if (space.arguments.empty()) {
            return space.constructor;
        }
        return space.constructor + "(" + joined(space.arguments) + ")";
    };
    std::vector<std::string> cases;
    for (const auto& row : missing) {
        std::string columns;
        for (const auto& space : row) {
            columns += (columns.empty() ? "" : ", ") + shown(space);
        }
        cases.push_back(std::move(columns));
    }

    return cases;
}

auto TypeChecker::aliasedType(const TypePtr& type) const -> TypePtr {
    const auto* named = type ? std::get_if<NamedType>(&type->kind) : nullptr;
    if (!named) {
        return nullptr;
    }
    const auto dot = named->name.rfind('.');
    const auto last = dot == std::string::npos ? named->name : named->name.substr(dot + 1);
    // Distinct types are nominal: `distinct type Meters = Integer` must
    // NOT collapse to Integer, so mirror resolveTypeExpr's precedence.
    // The program's own type of a prelude alias's name (`type
    // NumberParseError = Bad(String)` beside the prelude's `type
    // NumberParseError<T> = NumberParseError.NumberParseError<T>`) is
    // not that alias: expanding it made the two one type.
    if (named->shadowsPrelude || m_distinctTypes.count(resolveDistinctName(last)) ||
        m_recordFields.count(named->name)) {
        return nullptr;
    }
    // The type holds the alias by its identity.
    const auto alias = m_typeAliases.find(named->name);
    if (alias == m_typeAliases.end()) {
        return nullptr;
    }
    return named->typeArgs.empty() ? alias->second
                                   : substituteInterfaceGenerics(alias->second, named->typeArgs);
}

auto TypeChecker::expandTypeAliases(const TypePtr& type, int depth) const -> TypePtr {
    if (!type || depth > 8) {
        return type;
    }
    auto recur = [&](const TypePtr& inner) { return expandTypeAliases(inner, depth + 1); };
    if (auto* named = std::get_if<NamedType>(&type->kind)) {
        if (const auto aliased = aliasedType(type)) {
            return expandTypeAliases(aliased, depth + 1);
        }
        std::vector<TypePtr> args;
        for (const auto& arg : named->typeArgs) {
            args.push_back(recur(arg));
        }
        if (args.empty()) {
            return type;
        }
        return Type::named(named->name, std::move(args));
    }
    if (auto* list = std::get_if<ListType>(&type->kind)) {
        return Type::list(recur(list->element));
    }
    if (auto* optional = std::get_if<OptionalType>(&type->kind)) {
        return Type::optional(recur(optional->inner));
    }
    if (auto* map = std::get_if<MapType>(&type->kind)) {
        return Type::map(recur(map->key), recur(map->value));
    }
    if (auto* tuple = std::get_if<TupleType>(&type->kind)) {
        std::vector<TypePtr> elements;
        for (const auto& element : tuple->elements) {
            elements.push_back(recur(element));
        }
        return Type::tuple(std::move(elements));
    }
    if (auto* fn = std::get_if<FuncType>(&type->kind)) {
        std::vector<TypePtr> params;
        for (const auto& param : fn->params) {
            params.push_back(recur(param));
        }
        return Type::func(std::move(params), recur(fn->result), fn->block, fn->foul);
    }
    if (auto* intersection = std::get_if<IntersectionType>(&type->kind)) {
        std::vector<TypePtr> members;
        for (const auto& member : intersection->members) {
            members.push_back(recur(member));
        }
        return Type::intersection(std::move(members));
    }
    if (auto* record = std::get_if<RecordType>(&type->kind)) {
        std::vector<std::pair<std::string, TypePtr>> fields;
        for (const auto& [name, fieldType] : record->fields) {
            fields.emplace_back(name, recur(fieldType));
        }
        return Type::record(std::move(fields));
    }
    return type;
}

auto TypeChecker::normalizeIntersection(TypePtr type) const -> TypePtr {
    auto* meet = std::get_if<IntersectionType>(&type->kind);
    if (!meet) {
        return type;
    }

    TypePtr concreteRecord;
    for (const auto& member : meet->members) {
        auto* named = std::get_if<NamedType>(&member->kind);
        if (!named || !(findRecordFields(*named) != m_recordFields.end())) {
            continue;
        }
        if (concreteRecord && !typesEqual(concreteRecord, member)) {
            const auto& left = std::get<NamedType>(concreteRecord->kind).name;
            const auto& right = named->name;
            return Type::never(left, right);
        }
        concreteRecord = member;
    }
    if (!concreteRecord) {
        return type;
    }

    for (const auto& member : meet->members) {
        if (typesEqual(member, concreteRecord)) {
            continue;
        }
        if (!argMatchesParam(concreteRecord, member)) {
            return Type::never();
        }
    }
    return concreteRecord;
}

auto TypeChecker::resolveTemporaryType(
    const ast::TypeExpr& typeExpr, std::unordered_map<std::string, TypePtr>& genericVars)
    -> TypePtr {
    auto resolved = resolveTypeExprNode(typeExpr, genericVars);
    m_annotatedAliases.erase(&typeExpr);
    m_writtenTypes.erase(&typeExpr);

    return resolved;
}

auto TypeChecker::resolveTypeExpr(
    const ast::TypeExpr& typeExpr, std::unordered_map<std::string, TypePtr>& genericVars)
    -> TypePtr {
    auto resolved = resolveTypeExprNode(typeExpr, genericVars);
    m_writtenTypes[&typeExpr] = resolved;
    // The record a written type name means here, for code that holds only
    // the annotation (lowering's run-time guards).
    if ((std::holds_alternative<ast::TypeName>(typeExpr.kind) ||
         std::holds_alternative<ast::GenericType>(typeExpr.kind)) &&
        resolved) {
        if (const auto* named = std::get_if<NamedType>(&resolve(resolved)->kind)) {
            if (m_recordFields.count(named->name)) {
                m_annotatedRecords[&typeExpr] = named->name;
            }
            // Any declared type, for tooling's go-to-definition.
            if (m_declaredTypeArity.count(named->name)) {
                m_annotatedTypes[&typeExpr] = named->name;
            }
            // A generic type written bare is a missing argument, not "any
            // instantiation": `scaled(m: Measure)` read as `Measure<anything>`
            // (docs/typechecker-hm-plan.md §8.1, fix 3). A `make` target says
            // every instantiation on purpose, and `Type` carries no argument.
            if (const auto* written = std::get_if<ast::TypeName>(&typeExpr.kind);
                written && !typeExpr.namesType && named->typeArgs.empty() &&
                !m_makeTargetNodes.contains(&typeExpr) && named->name != kex::names::kTypeRecord &&
                written->dotted() != kex::names::kThisType) {
                std::size_t declared = 0;
                if (const auto arity = m_declaredTypeArity.find(named->name);
                    arity != m_declaredTypeArity.end()) {
                    declared = arity->second;
                } else if (m_importedInterfaces) {
                    // An imported type: `Measure` from the stdlib.
                    if (const auto imported = m_importedInterfaces->typeArities.find(named->name);
                        imported != m_importedInterfaces->typeArities.end()) {
                        declared = imported->second;
                    }
                }
                if (declared > 0) {
                    reportTypeArgumentCount(typeExpr, written->dotted(), declared, 0);
                }
            }
        }
    }
    // Every written name with what it resolved to, for tooling's hover. An
    // annotation is resolved more than once (registration, then the check);
    // the last, made in its own scope, is the one kept.
    if (resolved && typeExpr.location.line > 0) {
        const auto* name = std::get_if<ast::TypeName>(&typeExpr.kind);
        if (const auto* generic = std::get_if<ast::GenericType>(&typeExpr.kind)) {
            name = &generic->name;
        }
        if (name && !name->parts.empty()) {
            m_typeReferences.push_back(
                {typeExpr.location, name->dotted(), resolved,
                 m_inMakeBlock ? m_currentMakeType : nullptr});
        }
    }
    return resolved;
}

auto TypeChecker::atImplementingType(Signature signature, const TypePtr& implementingType)
    -> std::optional<Signature> {
    // `make Box` is every instantiation: as `Box<V>`, it can match `F<A>`.
    auto applied = implementingType;
    if (const auto* named = std::get_if<NamedType>(&implementingType->kind);
        named && named->typeArgs.empty()) {
        std::size_t arity = 0;
        if (const auto declaredArity = m_declaredTypeArity.find(named->name);
            declaredArity != m_declaredTypeArity.end()) {
            arity = declaredArity->second;
        } else if (m_importedInterfaces) {
            if (const auto imported = m_importedInterfaces->typeArities.find(named->name);
                imported != m_importedInterfaces->typeArities.end()) {
                arity = imported->second;
            }
        }
        if (arity > 0) {
            std::vector<TypePtr> args;
            for (std::size_t i = 0; i < arity; ++i) {
                args.push_back(freshTypeVar());
            }
            applied = Type::named(named->name, std::move(args));
        }
    }
    const auto* declaredReceiver =
        signature.params.empty() ? nullptr : std::get_if<TypeApp>(&signature.params.front()->kind);
    const auto* head =
        declaredReceiver ? std::get_if<TypeVar>(&declaredReceiver->head->kind) : nullptr;
    auto implementing = applicationOf(applied);
    // `make Tagged<_, E>` is `Tagged<_, E>` applied to what its holes leave
    // open, as `F<A>` is `F` applied to `A`. Matched argument for argument,
    // the two never lined up, and `fmap(f)` took no requirement: `f(@item,
    // 0)` was accepted, and crashed on BEAM (found by `make
    // fuzz-metamorphic`). Each hole is a fresh letter of its own.
    if (head && implementing) {
        implementing = reshapedApplication(*implementing, declaredReceiver->args.size());
        for (auto& arg : implementing->args) {
            if (isTypeHole(arg)) {
                arg = freshTypeVar();
            }
        }
    }
    if (!head || !implementing || implementing->args.size() != declaredReceiver->args.size()) {
        return std::nullopt;
    }
    // `F` is the implementing type's constructor, and the receiver's letters
    // its arguments, wherever the signature writes them.
    std::unordered_map<int, TypePtr> filled;
    for (std::size_t i = 0; i < declaredReceiver->args.size(); ++i) {
        if (const auto* letter = std::get_if<TypeVar>(&declaredReceiver->args[i]->kind)) {
            filled[letter->id] = implementing->args[i];
        }
    }
    const int headId = head->id;
    std::function<TypePtr(const TypePtr&)> fill = [&](const TypePtr& type) -> TypePtr {
        if (!type) {
            return type;
        }
        if (const auto* app = std::get_if<TypeApp>(&type->kind)) {
            const auto* appHead = std::get_if<TypeVar>(&app->head->kind);
            if (appHead && appHead->id == headId) {
                std::vector<TypePtr> args;
                for (const auto& arg : app->args) {
                    args.push_back(fill(arg));
                }
                return applyConstructor(implementing->head, std::move(args));
            }
        }
        if (const auto* letter = std::get_if<TypeVar>(&type->kind)) {
            if (const auto found = filled.find(letter->id); found != filled.end()) {
                return found->second;
            }
        }
        return mapTypeChildren(type, fill);
    };
    for (auto& param : signature.params) {
        param = fill(param);
    }
    signature.params.front() = applied;
    signature.result = fill(signature.result);
    return signature;
}

auto TypeChecker::constructorRequirementAt(
    const Signature& required, const TypePtr& implementingType) -> std::optional<Signature> {
    if (required.params.empty() || !required.params.front() ||
        !std::holds_alternative<TypeApp>(required.params.front()->kind)) {
        return std::nullopt;
    }
    // Each implementation's own letters, never the trait's.
    std::unordered_map<int, TypePtr> fresh;
    std::function<TypePtr(const TypePtr&)> freshen = [&](const TypePtr& type) -> TypePtr {
        if (const auto* letter = type ? std::get_if<TypeVar>(&type->kind) : nullptr) {
            auto [found, added] = fresh.try_emplace(letter->id);
            if (added) {
                found->second = freshTypeVar();
            }
            return found->second;
        }
        if (const auto* app = type ? std::get_if<TypeApp>(&type->kind) : nullptr) {
            // The head stays the trait's `F`, which atImplementingType replaces.
            std::vector<TypePtr> args;
            for (const auto& arg : app->args) {
                args.push_back(freshen(arg));
            }
            return Type::app(app->head, std::move(args));
        }
        return type ? mapTypeChildren(type, freshen) : type;
    };
    auto signature = required;
    for (auto& param : signature.params) {
        param = freshen(param);
    }
    signature.result = freshen(signature.result);
    auto applied = atImplementingType(std::move(signature), implementingType);
    if (applied) {
        applied->params.erase(applied->params.begin());
    }
    return applied;
}

auto TypeChecker::traitRequirementInDefault(const Signature& required) -> Signature {
    const int varMark = m_nextTypeVar;
    const auto letters = m_currentTrait
                             ? m_traitParameterLetters.find({m_currentTrait->name, required.name})
                             : m_traitParameterLetters.end();
    // The trait's parameters are the default's own letters; the rest are this
    // call's.
    std::unordered_map<int, TypePtr> renamed;
    if (letters != m_traitParameterLetters.end()) {
        for (const auto& [parameter, id] : letters->second) {
            if (const auto own = m_bodyTypeVars.find(parameter); own != m_bodyTypeVars.end()) {
                renamed.emplace(id, own->second);
            }
        }
    }
    std::function<TypePtr(const TypePtr&)> rename = [&](const TypePtr& type) -> TypePtr {
        if (const auto* letter = type ? std::get_if<TypeVar>(&type->kind) : nullptr) {
            auto [found, added] = renamed.try_emplace(letter->id);
            if (added) {
                found->second = freshTypeVar();
            }
            return found->second;
        }
        return type ? mapTypeChildren(type, rename) : type;
    };
    auto signature = required;
    signature.params = requirementParams(required);
    for (auto& param : signature.params) {
        param = rename(param);
    }
    signature.result = rename(signature.result);
    // The receiver is `this`, the default's `This`: put before the rest, or in
    // place of the `F<A>` a trait over a constructor writes.
    if (implicitReceivers(required) == 1) {
        signature.params.insert(signature.params.begin(), m_currentMakeType);
    } else if (!signature.params.empty()) {
        signature.params.front() = m_currentMakeType;
    }
    // Its own letters are each call's: one `A` for the seed and the block.
    generalizeSignature(signature, varMark, nullptr, true);
    return signature;
}

auto TypeChecker::ownType(const TypePtr& type) const -> TypePtr {
    const auto* named = type ? std::get_if<NamedType>(&type->kind) : nullptr;
    if (!named || named->shadowsPrelude || !m_preludeShadows.contains(named->name)) {
        return type;
    }
    auto own = *named;
    own.shadowsPrelude = true;
    return std::make_shared<Type>(Type{std::move(own)});
}

auto TypeChecker::findRecordFields(const NamedType& named) const
    -> std::unordered_map<std::string, std::unordered_map<std::string, TypePtr>>::const_iterator {
    if (!named.shadowsPrelude && m_preludeShadows.contains(named.name)) {
        return m_recordFields.find(preludeRecordKey(named.name));
    }
    return m_recordFields.find(resolveRecordName(named.name));
}

auto TypeChecker::resolveTypeExprNode(
    const ast::TypeExpr& typeExpr, std::unordered_map<std::string, TypePtr>& genericVars)
    -> TypePtr {
    if (outOfStack(typeExpr.location)) {
        return Type::unknown();
    }
    // A written name the program declares for itself means its own type,
    // also when the prelude has a type of that name.
    const auto* written = std::get_if<ast::TypeName>(&typeExpr.kind);
    if (const auto* generic = std::get_if<ast::GenericType>(&typeExpr.kind)) {
        written = &generic->name;
    }
    const bool ownName =
        written && written->parts.size() == 1 && m_preludeShadows.contains(written->parts.front());
    auto resolved = std::visit(
        [this, &genericVars, &typeExpr](const auto& node) -> TypePtr {
            using T = std::decay_t<decltype(node)>;

            if constexpr (std::is_same_v<T, ast::TypeQuery>) {
                return resolveTypeQuery(node);
            } else if constexpr (std::is_same_v<T, ast::TypeSplice>) {
                // Generation replaces every splice it runs; one left over is
                // outside a generated declaration.
                if (m_reportedTypeSplices.insert(&typeExpr).second) {
                    error(diag::Code::TypeSpliceOutsideGeneration, typeExpr.location, {});
                }
                return Type::unknown();
            } else if constexpr (std::is_same_v<T, ast::TypeName>) {
                if (node.parts.empty()) {
                    return Type::unknown();
                }
                const std::string& last = node.parts.back();
                std::string qualified = node.dotted();
                // `This` inside a make block refers to the implementing type.
                if (last == names::kThisType && node.parts.size() == 1 && m_inMakeBlock &&
                    m_currentMakeType) {
                    return m_currentMakeType;
                }
                // `Never` — the bottom/uninhabited type for never-returning functions.
                // `Void` is an alias for the unit type `()` (Swift-style naming).
                if (last == kex::names::kNeverType && node.parts.size() == 1) {
                    return Type::never();
                }
                if (last == kex::names::kVoidType && node.parts.size() == 1) {
                    return Type::voidType();
                }
                // `Any` — escape hatch: unifies with everything (unknown message type
                // for Process<Any>, etc.). Treated as UnknownType at the type level.
                if (last == kex::names::kAnyType && node.parts.size() == 1) {
                    return Type::any();
                }
                // Single-letter identifiers are generic type variables (docs/
                // types.md Generics) — reuse the same TypeVar for repeated
                // occurrences of the same letter within this clause.
                if (last.size() == 1 && node.parts.size() == 1) {
                    auto it = genericVars.find(last);
                    if (it != genericVars.end()) {
                        checkBareConstructorLetter(typeExpr, last, it->second);
                        return it->second;
                    }
                    auto var = boundedPlaceholder(typeExpr, last);
                    genericVars[last] = var;
                    checkBareConstructorLetter(typeExpr, last, var);
                    return var;
                }
                if (node.parts.size() == 1) {
                    const auto recordName = resolveRecordName(last);
                    if (recordName != last) {
                        return Type::named(recordName);
                    }
                    // The program's own type wins over an imported alias of that
                    // bare name: `record Handler` beside Net.HTTP's `Handler`
                    // alias, which a parameter `h: Handler` used to resolve to,
                    // though nothing imported Net.HTTP.
                    if (m_programRecords.contains(last) ||
                        (m_adtDeclarations.contains(last) &&
                         !kex::isStandardLibrarySource(m_adtDeclarations.at(last).file))) {
                        return Type::named(last);
                    }
                } else {
                    // `FileMode.Write`: a nullary variant of the ADT the rest of
                    // the name resolves to, which is how a constructor is written
                    // as a type.
                    ast::TypeExpr owner;
                    owner.kind = ast::TypeName{{node.parts.begin(), node.parts.end() - 1}};
                    const auto ownerType = [&] {
                        const bool reporting = m_reportUnknownTypes;
                        m_reportUnknownTypes = false;
                        auto resolved = resolveTemporaryType(owner, genericVars);
                        m_reportUnknownTypes = reporting;
                        return resolved;
                    }();
                    if (const auto* adt = std::get_if<NamedType>(&ownerType->kind);
                        adt && adt->typeArgs.empty() && adt->variant.empty() &&
                        isNullaryVariant(adt->name, last)) {
                        return Type::variantOf(adt->name, last);
                    }
                    recordWithOwner(m_referencedModules, qualified);
                    // An imported module's alias, through the module the
                    // qualifier names (`Mock.Tick`, `M.Tick` under `using
                    // Mock, as: M`).
                    if (const auto reach = reachImportedAlias(node.parts); reach.identity) {
                        m_annotatedAliases[&typeExpr] = *reach.identity;
                        return aliasBody(*reach.identity);
                    }
                    if (auto nominal = qualifiedNominalType(qualified)) {
                        return Type::named(*nominal);
                    }
                }
                if (auto known = m_globals.get(last)) {
                    return known;
                }
                // Trait-only names (Float, Number, Comparable, ...) have no
                // concrete Type — m_globals deliberately has no entry for them
                // (see check()'s comment) — so a param annotated `Float` means
                // "any T satisfying Float", same as an explicit constraint.
                if (const auto trait =
                        resolveTraitReference(qualified, m_currentModulePath, nullptr, false);
                    m_traits.get(trait)) {
                    // What the spelling means here, for code that sees only the
                    // spelling (the run-time dispatchers' guards); the numeric
                    // constraints are the language's own types.
                    if (!isPrimitiveTypeName(trait)) {
                        m_writtenTraits[writtenKey(m_currentModulePath, qualified)] = trait;
                    }
                    return Type::constrained(trait, trait);
                }
                if (auto distinct = resolveDistinctName(last); m_distinctTypes.count(distinct)) {
                    return Type::named(distinct);
                }
                // An alias written bare: the one the scope reaches (this
                // module's `type Level = :debug | :info`, `Handler` under
                // `using Net.HTTP`), or out of reach, as a module's record
                // would be (`Tick` with no `using Mock`).
                if (node.parts.size() == 1) {
                    if (const auto alias = aliasNamed(last)) {
                        m_annotatedAliases[&typeExpr] = *alias;
                        return aliasBody(*alias);
                    }
                    const auto reach = reachImportedAlias(node.parts);
                    if (!reach.unreached.empty()) {
                        if (m_reportUnknownTypes && m_reportedUnknownTypes.insert(&node).second) {
                            if (reach.unreached.size() == 1) {
                                error(
                                    diag::Code::UndefinedConstructorOrTypeNotUsed,
                                    typeExpr.location,
                                    {{"name", last},
                                     {"module", kex::mangle::scopeOf(reach.unreached.front())}});
                            } else {
                                reportUnreachedName(
                                    "constructor or type", last, reach.unreached,
                                    typeExpr.location);
                            }
                        }
                        return Type::unknown();
                    }
                    if (privateAliasElsewhere(last)) {
                        reportUnknownType(node, typeExpr.location);
                        return Type::unknown();
                    }
                }
                // Bare `List` is the erased form of `[X]`, the way `type
                // List<X> = [X]` declares it. Left nominal, a `to(List)` result
                // matched no `[A]` receiver and every list function on it reported
                // whatever unrelated overload sorted first (`zip` blamed Range).
                if (last == kex::names::kListType && node.parts.size() == 1) {
                    return Type::list(Type::unknown());
                }
                if (node.parts.size() > 1) {
                    const bool isNominal = m_recordFields.count(qualified) ||
                                           m_adtVariants.count(qualified) ||
                                           (m_importedInterfaces &&
                                            m_importedInterfaces->recordArities.count(qualified));
                    // A qualified name means the type it spells or none: its last
                    // segment naming some type somewhere is not that type.
                    // `OptionParser.ParsedOptions`, for a record declared outside
                    // `module OptionParser`, was accepted, and the first field read
                    // on it chose Mock.Env's `values` instead.
                    if (!namesDeclaredType(qualified, qualified)) {
                        reportUnknownType(node, typeExpr.location);
                    }
                    // Not known here, a qualified name still names the type it
                    // spells. Cut to its last segment, `Net.Socket.TCP.Endpoint`
                    // in Net.HTTP's interface became a bare `Endpoint` (Net.Socket
                    // is not loaded where Net.HTTP is checked), which no user of
                    // `Server.localAddress` could resolve: `.port` on it was
                    // Unknown, and an undefined function passed the check.
                    (void)isNominal;
                    return Type::named(qualified);
                }
                if (!namesDeclaredType(qualified, last) || !unreachedImportedTypes(last).empty()) {
                    reportUnknownType(node, typeExpr.location);
                }
                return Type::named(resolveRecordName(last));
            } else if constexpr (std::is_same_v<T, ast::GenericType>) {
                std::vector<TypePtr> args;
                for (const auto& arg : node.args) {
                    args.push_back(arg ? resolveTypeExpr(*arg, genericVars) : Type::unknown());
                }
                std::string name = node.name.parts.empty() ? "" : node.name.parts.back();
                // `This<B>` in a make block: its target's constructor applied again,
                // the holes a type lambda leaves filled (`make Tagged<_, E>`:
                // `Tagged<B, E>`), or every argument replaced (#651 question 3).
                if (name == kex::names::kThisType && node.name.parts.size() == 1 && m_inMakeBlock &&
                    m_currentMakeType) {
                    if (const auto applied = applicationOf(resolve(m_currentMakeType))) {
                        auto filled = applied->args;
                        if (!m_currentMakeHoles.empty() &&
                            args.size() == m_currentMakeHoles.size()) {
                            for (std::size_t i = 0; i < args.size(); ++i) {
                                if (m_currentMakeHoles[i] < filled.size()) {
                                    filled[m_currentMakeHoles[i]] = args[i];
                                }
                            }
                            return applyConstructor(applied->head, std::move(filled));
                        }
                        if (args.size() == filled.size()) {
                            return applyConstructor(applied->head, std::move(args));
                        }
                        reportTypeArgumentCount(
                            typeExpr, name,
                            m_currentMakeHoles.empty() ? filled.size() : m_currentMakeHoles.size(),
                            args.size());
                    } else if (
                        const auto* bare =
                            std::get_if<NamedType>(&resolve(m_currentMakeType)->kind)) {
                        // A bare target (`make Box`): every argument the type declares.
                        std::size_t declared = 0;
                        if (const auto local = m_declaredTypeArity.find(bare->name);
                            local != m_declaredTypeArity.end()) {
                            declared = local->second;
                        } else if (m_importedInterfaces) {
                            if (const auto imported =
                                    m_importedInterfaces->typeArities.find(bare->name);
                                imported != m_importedInterfaces->typeArities.end()) {
                                declared = imported->second;
                            }
                        }
                        if (declared > 0 && args.size() == declared) {
                            return applyConstructor(Type::named(bare->name), std::move(args));
                        }
                        reportTypeArgumentCount(typeExpr, name, declared, args.size());
                    }
                    return Type::unknown();
                }
                // `F<A>`: a type variable applied, the head a constructor not
                // known yet (docs/typechecker-hm-plan.md §8.2). One `F` per clause,
                // shared with its other occurrences, bounded where `F is Functor`.
                if (node.name.parts.size() == 1 && name.size() == 1) {
                    auto head = genericVars.find(name);
                    if (head == genericVars.end()) {
                        head = genericVars.emplace(name, boundedPlaceholder(typeExpr, name)).first;
                    }
                    // Its kind: a bound over constructors of one argument
                    // (`F is Functor`, `Functor<F<_>>`) takes one, and a bound
                    // plain types implement (`T is Showable`) takes none
                    // (kexhq/kex#1169): `T<Integer>` was accepted there, and
                    // its uses failed with messages that never said why.
                    std::vector<TypePtr> bounds{head->second};
                    if (const auto* both = std::get_if<IntersectionType>(&head->second->kind)) {
                        bounds = both->members;
                    }
                    const TraitDef* plainBound = nullptr;
                    bool constructorBound = false;
                    for (const auto& member : bounds) {
                        const auto* bound = std::get_if<ConstrainedType>(&member->kind);
                        const auto* trait = bound ? m_traits.get(bound->traitName) : nullptr;
                        if (!trait) {
                            continue;
                        }
                        if (!trait->paramKinds.empty() && trait->paramKinds[0] > 0) {
                            constructorBound = true;
                            if (trait->paramKinds[0] != args.size()) {
                                reportTypeArgumentCount(
                                    typeExpr, name, trait->paramKinds[0], args.size());
                            }
                        } else if (!plainBound) {
                            plainBound = trait;
                        }
                    }
                    if (plainBound && !constructorBound) {
                        errorOnce(
                            diag::Code::PlainLetterApplied, typeExpr.location,
                            {{"name", name}, {"trait", plainBound->name}});
                        // Reported here: the uses of a type that cannot be
                        // are not reported again, each with its own reason.
                        return Type::unknown();
                    }
                    return Type::app(head->second, std::move(args));
                }
                // As many type arguments as the type declares (kexhq/kex#648):
                // `Optional<Integer, String, Bool>` meant an Optional of Integer.
                // A bare name stays the type over any arguments.
                {
                    std::optional<std::size_t> declared;
                    if (name == kex::names::kOptionalType || name == kex::names::kListType) {
                        declared = 1;
                    } else if (name == kex::names::kResultType || name == kex::names::kMapType) {
                        declared = 2;
                    } else if (const auto found = m_declaredTypeArity.find(
                                   node.name.parts.size() > 1 ? node.name.dotted()
                                                              : resolveRecordName(name));
                               found != m_declaredTypeArity.end()) {
                        declared = found->second;
                    }
                    // `Type<T>` names a type as a value; the record carries no T.
                    if (declared && *declared != args.size() && name != kex::names::kTypeRecord) {
                        reportTypeArgumentCount(
                            typeExpr, node.name.dotted(), *declared, args.size());
                    }
                }
                // A qualified name means the type it spells and no other:
                // `Net.HTTP.Request<Binary>` written inside a module declaring
                // its own `Request` resolved to that local record by its last
                // segment alone (kexhq/kex#476).
                if (node.name.parts.size() > 1) {
                    // An imported module's alias, through the module the
                    // qualifier names.
                    if (const auto alias = importedAliasReached(node.name.parts)) {
                        return substituteInterfaceGenerics(alias, args);
                    }
                    std::string qualified = node.name.dotted();
                    if (auto nominal = qualifiedNominalType(qualified)) {
                        return Type::named(*nominal, std::move(args));
                    }
                }
                if (name == kex::names::kOptionalType && args.size() == 1) {
                    return Type::optional(args[0]);
                }
                if (name == kex::names::kMapType && args.size() == 2) {
                    return Type::map(args[0], args[1]);
                }
                // `List<T>` is `[T]`, matching what the prelude-interface and
                // KexI readers already build for the same spelling.
                if (name == kex::names::kListType && args.size() == 1) {
                    return Type::list(args[0]);
                }
                if (auto distinct = resolveDistinctName(name); m_distinctTypes.count(distinct)) {
                    return Type::named(distinct, std::move(args));
                }
                // An applied generic alias is its body with the arguments put in:
                // `Predicate<E>` for `type Predicate<E> = E -> Bool` is `E -> Bool`.
                // Left as a named type, no lambda ever matched it (#337).
                // One whose body is not read yet stays named, to be expanded later.
                if (node.name.parts.size() == 1 && !m_recordFields.count(resolveRecordName(name))) {
                    if (const auto alias = aliasNamed(name)) {
                        m_annotatedAliases[&typeExpr] = *alias;
                        const auto body = m_typeAliases.find(*alias);
                        return body == m_typeAliases.end()
                                   ? Type::named(*alias, std::move(args))
                                   : substituteInterfaceGenerics(body->second, args);
                    }
                }
                if (node.name.parts.size() > 1) {
                    std::string qualified = node.name.dotted();
                    if (m_adtVariants.count(qualified)) {
                        return Type::named(qualified, std::move(args));
                    }
                }
                if (!namesDeclaredType(node.name.dotted(), name) ||
                    (node.name.parts.size() == 1 && !unreachedImportedTypes(name).empty())) {
                    reportUnknownType(node.name, typeExpr.location);
                }
                return Type::named(resolveRecordName(name), std::move(args));
            } else if constexpr (std::is_same_v<T, ast::FunctionType>) {
                // Same ambiguity as annotationToSignature: `A -> B -> C` and
                // `A -> (B -> C)` build the identical right-nested FunctionType,
                // so once inside this chain, a parenthesized result marks a
                // genuine function-typed RESULT rather than another curried
                // parameter, and stops the unroll.
                //
                // `() -> R` takes no parameters: it is how the type of a
                // function with none is printed. Read as one Void argument,
                // it made `f()` on an `f: () -> Integer` ask for an argument
                // (kexhq/kex#884). The rest of the chain is the result.
                if (const auto* unit =
                        node.param ? std::get_if<ast::TupleType>(&node.param->kind) : nullptr;
                    unit && unit->elements.empty()) {
                    return Type::func(
                        {},
                        node.result ? resolveTypeExpr(*node.result, genericVars) : Type::unknown());
                }
                std::vector<TypePtr> params;
                params.push_back(
                    node.param ? resolveTypeExpr(*node.param, genericVars) : Type::unknown());
                const ast::TypeExpr* resultExpr = node.result.get();
                while (resultExpr && !resultExpr->parenthesized) {
                    const auto* next = std::get_if<ast::FunctionType>(&resultExpr->kind);
                    if (!next) {
                        break;
                    }
                    params.push_back(
                        next->param ? resolveTypeExpr(*next->param, genericVars) : Type::unknown());
                    resultExpr = next->result.get();
                }
                auto result =
                    resultExpr ? resolveTypeExpr(*resultExpr, genericVars) : Type::unknown();
                return Type::func(std::move(params), std::move(result));
            } else if constexpr (std::is_same_v<T, ast::BlockType>) {
                std::vector<TypePtr> params;
                for (const auto& param : node.params) {
                    params.push_back(
                        param ? resolveTypeExpr(*param, genericVars) : Type::unknown());
                }
                auto result =
                    node.inner ? resolveTypeExpr(*node.inner, genericVars) : Type::unknown();
                return Type::func(std::move(params), std::move(result), true);
            } else if constexpr (std::is_same_v<T, ast::TupleType>) {
                // `()` written as a type is the unit, Void: what `IO.printLine`
                // answers is a `()`, so a `Block<[()]>` collects it.
                if (node.elements.empty()) {
                    return Type::voidType();
                }
                std::vector<TypePtr> elements;
                for (const auto& elem : node.elements) {
                    elements.push_back(
                        elem ? resolveTypeExpr(*elem, genericVars) : Type::unknown());
                }
                return Type::tuple(std::move(elements));
            } else if constexpr (std::is_same_v<T, ast::ListType>) {
                return Type::list(
                    node.element ? resolveTypeExpr(*node.element, genericVars) : Type::unknown());
            } else if constexpr (std::is_same_v<T, ast::MapType>) {
                return Type::map(
                    node.key ? resolveTypeExpr(*node.key, genericVars) : Type::unknown(),
                    node.value ? resolveTypeExpr(*node.value, genericVars) : Type::unknown());
            } else if constexpr (std::is_same_v<T, ast::OptionalType>) {
                return Type::optional(
                    node.inner ? resolveTypeExpr(*node.inner, genericVars) : Type::unknown());
            } else if constexpr (std::is_same_v<T, ast::UnionType>) {
                // `A | B | C` parses as `(A | B) | C`, and is one union of three:
                // nested, a match with an arm for each left out `A | B`
                // (kexhq/kex#1404).
                std::vector<TypePtr> members;
                for (const auto* side : {&node.left, &node.right}) {
                    auto member = *side ? resolveTypeExpr(**side, genericVars) : Type::unknown();
                    const bool nested =
                        *side && std::holds_alternative<ast::UnionType>((*side)->kind);
                    if (const auto* inner =
                            nested ? std::get_if<UnionType>(&member->kind) : nullptr) {
                        members.insert(members.end(), inner->members.begin(), inner->members.end());
                    } else {
                        members.push_back(std::move(member));
                    }
                }
                auto written = std::make_shared<Type>(Type{UnionType{std::move(members)}});
                reportIndistinguishable(written, typeExpr.location);
                return written;
            } else if constexpr (std::is_same_v<T, ast::IntersectionType>) {
                std::vector<TypePtr> members;
                members.push_back(
                    node.left ? resolveTypeExpr(*node.left, genericVars) : Type::unknown());
                members.push_back(
                    node.right ? resolveTypeExpr(*node.right, genericVars) : Type::unknown());
                return normalizeIntersection(Type::intersection(std::move(members)));
            } else if constexpr (std::is_same_v<T, ast::RecordType>) {
                std::vector<std::pair<std::string, TypePtr>> fields;
                for (const auto& [name, fieldType] : node.fields) {
                    fields.emplace_back(
                        name,
                        fieldType ? resolveTypeExpr(*fieldType, genericVars) : Type::unknown());
                }
                return Type::record(std::move(fields));
            } else if constexpr (std::is_same_v<T, ast::AtomType>) {
                return Type::atom(node.name);
            } else if constexpr (std::is_same_v<T, ast::GenericVar>) {
                auto it = genericVars.find(node.name);
                if (it != genericVars.end()) {
                    checkBareConstructorLetter(typeExpr, node.name, it->second);
                    return it->second;
                }
                auto var = boundedPlaceholder(typeExpr, node.name);
                genericVars[node.name] = var;
                checkBareConstructorLetter(typeExpr, node.name, var);
                return var;
            } else {
                return Type::unknown();
            }
        },
        typeExpr.kind);
    return ownName ? ownType(resolved) : resolved;
}

// Rejects a constructor pattern that destructures the wrong number of values,
// recursively. Without this, `let Just(a, b) = Just(1)` reached the backends:
// the interpreter failed at runtime with "pattern mismatch — expected Just",
// and BEAM emitted Core Erlang that erlc rejected outright. A constructor's
// arity is known statically, so this belongs at compile time.
auto TypeChecker::alwaysReturns(const ast::Expr& expr) -> bool {
    if (std::holds_alternative<ast::ReturnExpr>(expr.kind)) {
        return true;
    }
    // A block exits iff its last expression does.
    if (const auto* block = std::get_if<ast::BlockExpr>(&expr.kind)) {
        return alwaysReturns(block->body);
    }
    return false;
}

auto TypeChecker::alwaysReturns(const std::vector<ast::ExprPtr>& body) -> bool {
    return !body.empty() && body.back() && alwaysReturns(*body.back());
}

auto TypeChecker::adtNameOfType(const TypePtr& type) const -> std::string {
    if (!type) {
        return "";
    }
    // `X?` has its own type kind rather than a NamedType, but the arms it can
    // be matched against are the prelude's `Optional` declaration.
    if (std::holds_alternative<OptionalType>(type->kind)) {
        return m_adtVariants.count("Optional") ? "Optional" : "";
    }
    if (const auto* named = std::get_if<NamedType>(&type->kind)) {
        if (m_adtVariants.count(named->name)) {
            return named->name;
        }
    }
    return "";
}

auto TypeChecker::constructorThroughType(const std::string& typePath, const std::string& name) const
    -> std::optional<std::string> {
    const auto declares = [&](const std::string& key) {
        const auto variants = m_adtVariants.find(key);
        return variants != m_adtVariants.end() &&
               std::find(variants->second.begin(), variants->second.end(), name) !=
                   variants->second.end();
    };
    const auto owners = m_constructorOwners.find(name);
    const bool own =
        declares(typePath) || declares(kex::mangle::memberOf(typePath)) ||
        (owners != m_constructorOwners.end() &&
         std::any_of(
             owners->second.begin(), owners->second.end(), [&](const ConstructorOwner& owner) {
                 return owner.adt == typePath || owner.adt.ends_with("." + typePath);
             }));
    if (!own) {
        return std::nullopt;
    }
    const auto dot = typePath.rfind('.');
    return dot == std::string::npos ? name : typePath.substr(0, dot) + "." + name;
}

auto TypeChecker::namesConstant(const ast::ConstructorPattern& pattern) -> bool {
    if (!pattern.args.empty() || !pattern.value) {
        return false;
    }
    if (pattern.isExpanded) {
        return true;
    }
    if (!pattern.module.empty()) {
        const auto module = resolveModulePath(pattern.module, pattern.name);
        const auto key = kex::mangle::qualify(module, pattern.name);
        if (m_constructorResult.contains(key)) {
            return false;
        }
        const auto reads = [](const Signature& signature) { return signature.params.empty(); };
        if (const auto own = m_userSignatures.find(key); own != m_userSignatures.end()) {
            return std::any_of(own->second.begin(), own->second.end(), reads);
        }
        if (!m_importedInterfaces) {
            return false;
        }
        const auto imported = m_importedInterfaces->modules.find(module);
        if (imported == m_importedInterfaces->modules.end()) {
            return false;
        }
        const auto exports = imported->second.exports.find(pattern.name);
        return exports != imported->second.exports.end() &&
               std::any_of(
                   exports->second.begin(), exports->second.end(),
                   [&](const ImportedFunction& function) {
                       return !function.isConstructor && reads(function.signature);
                   });
    }
    if (constructorArityInScope(pattern.name) || m_constructorArity.contains(pattern.name) ||
        namesKnownType(pattern.name) || builtinType(pattern.name)) {
        return false;
    }
    // A `let LIMIT = 8` of the function it is in, or a module's or the file's.
    if (constantType(pattern.name)) {
        return true;
    }
    const auto bound = lookupVar(pattern.name);
    return bound && !std::holds_alternative<UnknownType>(resolve(bound)->kind);
}

auto TypeChecker::comparesConstant(const ast::Pattern& pattern) const -> bool {
    bool found = false;
    ast::forEachSubPattern(pattern, [&](const ast::Pattern& nested) {
        found = found || m_constantPatterns.contains(&nested);
    });
    return found;
}

auto TypeChecker::checkPatternConstructorOwner(const ast::Pattern& pattern, const TypePtr& expected)
    -> void {
    std::string ctorName;
    if (const auto* ctor = std::get_if<ast::ConstructorPattern>(&pattern.kind)) {
        ctorName = ctor->name;
        // `Shades.Light`: the module written must be the one declaring it.
        if (!ctor->module.empty()) {
            const auto module = resolveModulePath(ctor->module, ctor->name);
            const auto owners = m_constructorOwners.find(ctor->name);
            const bool declared =
                m_constructorResult.contains(kex::mangle::qualify(module, ctor->name)) ||
                (owners != m_constructorOwners.end() &&
                 std::any_of(
                     owners->second.begin(), owners->second.end(),
                     [&](const ConstructorOwner& owner) {
                         return owner.module == module || owner.adt.starts_with(module + ".");
                     }));
            // `Shape.Box(x) =>`: the same mistake as `Shape.Box(3)` in an
            // expression. Both backends match on the tag alone and ignore
            // what is written before it, so only the checker catches it. The
            // path must name that type itself: an unreachable `Permission`
            // is not `FS.Permission`.
            if (!declared) {
                const bool namesType = m_adtVariants.contains(ctor->module) ||
                                       m_adtVariants.contains(kex::mangle::memberOf(ctor->module));
                if (const auto written = namesType
                                             ? constructorThroughType(ctor->module, ctor->name)
                                             : std::nullopt) {
                    error(
                        diag::Code::ConstructorThroughType, pattern.location,
                        {{"name", ctor->name}, {"type", ctor->module}, {"written", *written}});
                    return;
                }
                error(
                    diag::Code::ModuleHasNoConstructor, pattern.location,
                    {{"module", ctor->module}, {"name", ctor->name}});
                return;
            }
        } else if (const auto declaring = moduleOfUnreachableConstructor(ctor->name);
                   !declaring.empty()) {
            reportUnreachableConstructor(ctor->name, declaring, pattern.location);
            return;
        }
    } else {
        return;
    }

    const auto adt = adtNameOfType(expected);
    if (adt.empty()) {
        // A value whose type is settled and has no constructors at all — a
        // Bool, a number, a list, a record — can't match an ADT's
        // constructor. `match FS.File.writeBytes(...)` (a Bool) with `Ok`
        // and `Error` arms compiled and died with "no matching clause".
        // So can an opaque type a library declares without a body
        // (`type UnixConnection`): a handle, never a Result. Anything still
        // open (a type variable, a union, a trait, unknown) is left alone.
        const auto owner = m_adtOfConstructor.find(ctorName);
        if (!expected) {
            return;
        }
        const auto& kind = expected->kind;
        const auto* named = std::get_if<NamedType>(&kind);
        const bool closed =
            std::holds_alternative<PrimitiveType>(kind) ||
            std::holds_alternative<SizedIntType>(kind) ||
            std::holds_alternative<SizedFloatType>(kind) ||
            std::holds_alternative<FuncType>(kind) || std::holds_alternative<TupleType>(kind) ||
            std::holds_alternative<ListType>(kind) || std::holds_alternative<MapType>(kind) ||
            std::holds_alternative<RecordType>(kind) ||
            (named && (named->typeArgs.empty() || owner == m_adtOfConstructor.end()) &&
             m_recordFields.count(named->name)) ||
            (named && declaredWithoutConstructors(named->name));
        if (!closed) {
            return;
        }
        // No constructor, constant or type at all (`LIMTI =>`): the arm could
        // never match, and nothing said so.
        if (owner == m_adtOfConstructor.end()) {
            const auto& written = std::get<ast::ConstructorPattern>(pattern.kind);
            if (written.module.empty() && ctorName.size() > 1 && !namesKnownType(ctorName) &&
                builtinType(ctorName) == nullptr && !isTrait(ctorName) &&
                !constructorArityInScope(ctorName) && !bareTypeDeclared(ctorName)) {
                reportUndefined("constructor or type", ctorName, pattern.location);
            }
            return;
        }
        error(
            diag::Code::PatternConstructorOfOtherType, pattern.location,
            {{"name", ctorName}, {"owner", owner->second}, {"type", typeToString(expected)}});
        return;
    }

    // The matched ADT declaring the constructor settles it. The bare-name
    // owner table cannot: `WorkQueue.Pending`'s own `Done` shares its
    // spelling with Control.Retry's, which owns that entry.
    if (const auto variants = m_adtVariants.find(adt);
        variants != m_adtVariants.end() &&
        std::find(variants->second.begin(), variants->second.end(), ctorName) !=
            variants->second.end()) {
        m_patternConstructors[&pattern] = adt;
        // A spelling constructors of several arities share is destructured
        // as the matched ADT's (checkPatternArity leaves it to here).
        const auto& written = std::get<ast::ConstructorPattern>(pattern.kind);
        if (const auto arity = spellingHasSeveralArities(ctorName)
                                   ? constructorArityOf(adt, ctorName)
                                   : std::nullopt;
            arity && *arity != written.args.size()) {
            error(
                diag::Code::ConstructorPatternArity, pattern.location,
                {{"name", ctorName},
                 {"count", std::to_string(*arity)},
                 {"given", std::to_string(written.args.size())}});
        }
        return;
    }
    auto owner = m_adtOfConstructor.find(ctorName);
    if (owner == m_adtOfConstructor.end()) {
        // A name no type declares at all can't be one of the matched ADT's
        // variants, whose list is complete — `Some(p)` against an `X?`
        // otherwise compiled and failed at runtime with "no matching
        // clause". A qualified name may resolve elsewhere; leave it be.
        if (ctorName.find('.') != std::string::npos) {
            return;
        }
        const auto& variants = m_adtVariants.at(adt);
        std::string known;
        for (const auto& variant : variants) {
            known += (known.empty() ? "`" : ", `") + variant + "`";
        }
        error(
            diag::Code::PatternNotAConstructorOf, pattern.location,
            {{"name", ctorName}, {"type", adt}, {"constructors", known}});
        return;
    }
    if (owner->second == adt) {
        return;
    }

    error(
        diag::Code::PatternConstructorOfOtherType, pattern.location,
        {{"name", ctorName}, {"owner", owner->second}, {"type", adt}});
}

auto TypeChecker::checkPatternArity(const ast::Pattern& pattern) -> void {
    std::visit(
        [this, &pattern](const auto& node) {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, ast::ConstructorPattern>) {
                std::optional<size_t> expected;
                bool isRecord = false;
                // The bare-name table holds top-level constructors only. A
                // qualified `FS.ReadFailed(path, why)` names the module's own,
                // not the prelude's nullary `ReadFailed` of the same spelling.
                if (!node.module.empty()) {
                    // Checked against its declaring type by
                    // checkPatternConstructorOwner.
                } else if (const auto* local = enclosingModuleConstructor(node.name)) {
                    expected = local->arity;
                } else if (auto it = m_constructorArity.find(node.name);
                           it != m_constructorArity.end()) {
                    expected = it->second;
                } else if (auto record = m_recordFields.find(node.name);
                           record != m_recordFields.end()) {
                    expected = record->second.size();
                    isRecord = true;
                } else if (m_importedInterfaces) {
                    auto imported = m_importedInterfaces->recordArities.find(node.name);
                    if (imported != m_importedInterfaces->recordArities.end()) {
                        expected = imported->second;
                        isRecord = true;
                    }
                }
                // An unregistered name (imported/opaque) carries no arity to check,
                // and one several constructors of different arities share is
                // checked against the matched ADT's (checkPatternConstructorOwner).
                if (expected && *expected != node.args.size() &&
                    !spellingHasSeveralArities(node.name)) {
                    error(
                        isRecord ? diag::Code::RecordPatternArity
                                 : diag::Code::ConstructorPatternArity,
                        pattern.location,
                        {{"name", node.name},
                         {"count", std::to_string(*expected)},
                         {"given", std::to_string(node.args.size())}});
                }
                for (const auto& arg : node.args) {
                    if (arg) {
                        checkPatternArity(*arg);
                    }
                }
            } else if constexpr (std::is_same_v<T, ast::ThisPattern>) {
                if (node.inner) {
                    checkPatternArity(*node.inner);
                }
            } else if constexpr (std::is_same_v<T, ast::RecordPattern>) {
                // A named record pattern asserts a concrete record type. Verify the
                // name is a known record and that every listed field belongs to it
                // (catches typos like `ParseError { valu, rest }`). Imported records
                // only expose an arity, so field names can't be checked there.
                if (!node.typeName.empty()) {
                    const auto recordName = resolveRecordName(node.typeName);
                    auto local = m_recordFields.find(recordName);
                    bool known = local != m_recordFields.end();
                    if (!known && m_importedInterfaces &&
                        m_importedInterfaces->recordArities.count(recordName)) {
                        known = true;
                    }
                    if (!known) {
                        error(
                            diag::Code::NotARecordType, pattern.location,
                            {{"name", node.typeName}});
                    } else if (local != m_recordFields.end()) {
                        for (const auto& field : node.fields) {
                            if (!field.isStringKey && !local->second.count(field.name)) {
                                error(
                                    diag::Code::RecordPatternUnknownField, pattern.location,
                                    {{"record", node.typeName}, {"field", field.name}});
                            }
                        }
                    }
                }
                for (const auto& field : node.fields) {
                    if (field.pattern) {
                        checkPatternArity(**field.pattern);
                    }
                }
            } else if constexpr (std::is_same_v<T, ast::ListPattern>) {
                for (const auto& element : node.elements) {
                    if (element) {
                        checkPatternArity(*element);
                    }
                }
                if (node.rest) {
                    checkPatternArity(**node.rest);
                }
            } else if constexpr (std::is_same_v<T, ast::TuplePattern>) {
                for (const auto& element : node.elements) {
                    if (element) {
                        checkPatternArity(*element);
                    }
                }
            }
        },
        pattern.kind);
}

auto TypeChecker::isNeverTuple(const TypePtr& type) const -> bool {
    const auto* named = std::get_if<NamedType>(&type->kind);
    return std::holds_alternative<PrimitiveType>(type->kind) ||
           std::holds_alternative<ListType>(type->kind) ||
           std::holds_alternative<MapType>(type->kind) ||
           std::holds_alternative<FuncType>(type->kind) ||
           std::holds_alternative<RecordType>(type->kind) ||
           (named && findRecordFields(*named) != m_recordFields.end());
}

// A list may hold tuples of two sizes, `[(1, 2), (1, 2, 3)]`, and
// `{ |(a, _)| a }` over it was accepted: BEAM raised a pattern mismatch at
// the second, and the walker dropped its last value.
auto TypeChecker::tupleMembersMatched(
    const ast::TuplePattern& pattern, SourceLocation location, const TypePtr& either) -> TypePtr {
    TypePtr matched;
    TypePtr missed;
    bool open = false;
    for (const auto& written : std::get<UnionType>(either->kind).members) {
        const auto member = resolve(written);
        const auto shape = resolve(distinctBacking(member));
        const auto* tuple = std::get_if<TupleType>(&shape->kind);
        if (tuple ? tuple->elements.size() != pattern.elements.size() : isNeverTuple(shape)) {
            missed = missed ? missed : member;
        } else if (!tuple) {
            open = true;
        } else if (!matched) {
            matched = shape;
        } else {
            std::vector<TypePtr> elements;
            const auto& before = std::get<TupleType>(matched->kind).elements;
            for (std::size_t i = 0; i < before.size(); ++i) {
                elements.push_back(joinBranchType(before[i], tuple->elements[i]));
            }
            matched = Type::tuple(std::move(elements));
        }
    }
    if (missed && !matched && !open) {
        error(diag::Code::TuplePatternNeverMatches, location, {{"type", typeToString(either)}});
    } else if (missed && m_patternIsParameter) {
        error(
            diag::Code::TupleParameterMayNotMatch, location,
            {{"type", typeToString(missed)}, {"given", std::to_string(pattern.elements.size())}});
    }
    return open ? nullptr : matched;
}

auto TypeChecker::bindPatternVars(const ast::Pattern& pat, TypePtr expected) -> void {
    if (outOfStack(pat.location)) {
        return;
    }
    expected = expected ? resolve(expected) : nullptr;
    if (const auto* name = std::get_if<ast::ConstructorPattern>(&pat.kind);
        name && namesConstant(*name)) {
        m_constantPatterns.insert(&pat);
        const auto constant = resolve(inferExpr(*name->value));
        if (expected && !mayEqual(expected, constant)) {
            error(
                diag::Code::LiteralPatternNeverMatches, pat.location,
                {{"literal", (name->module.empty() ? "" : name->module + ".") + name->name},
                 {"type", typeToString(expected)}});
        }
        return;
    }
    checkPatternConstructorOwner(pat, expected);
    std::visit(
        [this, &expected, &pat](const auto& node) {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, ast::VarPattern>) {
                if (node.name != "_") {
                    auto bound = expected ? expected : freshTypeVar();
                    declareVar(node.name, bound, m_patternBindsVar, pat.location);
                    m_boundPatternTypes[&pat] = bound;
                    // Kept so tooling can answer for the binding itself. Types are
                    // resolved once at the end of check(), because a fresh
                    // variable here may only learn what it is from a later use.
                    m_patternBindings.push_back({node.name, pat.location, bound});
                }
            } else if constexpr (std::is_same_v<T, ast::TypePattern>) {
                // The alternative's own type is what the binding has inside the
                // arm — that is the whole point of naming it.
                std::unordered_map<std::string, TypePtr> noGenerics;
                const auto written = node.type ? resolveTypeExpr(*node.type, noGenerics) : nullptr;
                if (!node.name.empty() && node.name != "_") {
                    auto bound = written ? written : freshTypeVar();
                    defineVar(node.name, bound);
                    m_patternBindings.push_back({node.name, pat.location, bound});
                }
            } else if constexpr (std::is_same_v<T, ast::ThisPattern>) {
                if (!m_currentMakeType) {
                    error(diag::Code::ReceiverPatternWithoutReceiver, pat.location);
                }
                if (node.inner) {
                    bindPatternVars(*node.inner, expected);
                }
            } else if constexpr (std::is_same_v<T, ast::ConstructorPattern>) {
                // `Just(n)` on an `Integer? | String?` holds either.
                expected = expected ? mergedApplications(expected) : nullptr;
                // Give each payload binding the type the constructor declares, the
                // way a record pattern below takes field types from the record.
                // Without it a binding had no type until some later use forced one,
                // so `Boxed(b) -> b.size` worked only because `.size` constrained
                // `b`, and the editor could say nothing about `b` itself.
                const ConstructorResult* declaration = nullptr;
                if (const auto matched = m_patternConstructors.find(&pat);
                    matched != m_patternConstructors.end()) {
                    declaration = constructorOf(matched->second, node.name);
                }
                if (auto found = m_constructorResult.find(node.name);
                    !declaration && found != m_constructorResult.end()) {
                    declaration = &found->second;
                }
                // A constructor declared inside a module is registered as
                // `Module::Name`. Find it the way a call does — through the
                // enclosing modules — and otherwise by the ADT being matched on,
                // which is how an imported one (`using Model`) is reached. Left
                // unfound, the payload stayed untyped, and `entry.fields` on a
                // record held in it resolved to whichever `fields` FUNCTION existed
                // rather than the record's own field.
                for (auto module = m_currentModulePath; !declaration && !module.empty();) {
                    if (auto found =
                            m_constructorResult.find(kex::mangle::qualify(module, node.name));
                        found != m_constructorResult.end()) {
                        declaration = &found->second;
                        break;
                    }
                    const auto dot = module.rfind('.');
                    if (dot == std::string::npos) {
                        break;
                    }
                    module.resize(dot);
                }
                if (!declaration && expected) {
                    if (const auto* scrutinee = std::get_if<NamedType>(&resolve(expected)->kind)) {
                        const auto suffix = std::string(kex::mangle::kSeparator) + node.name;
                        for (const auto& [key, candidate] : m_constructorResult) {
                            if (key.size() > suffix.size() && key.ends_with(suffix) &&
                                namedTypesMatch(candidate.adtName, scrutinee->name)) {
                                declaration = &candidate;
                                break;
                            }
                        }
                    }
                }
                // `Point(x, y)` on a record takes its fields in declared order,
                // as both backends match it (kexhq/kex#789); left untyped, `x`
                // unified with anything.
                std::vector<TypePtr> recordPayloads;
                if (!declaration) {
                    const auto record = resolveRecordName(node.name);
                    const auto order = m_recordFieldOrder.find(record);
                    const auto fields = m_recordFields.find(record);
                    if (order != m_recordFieldOrder.end() && fields != m_recordFields.end()) {
                        std::vector<TypePtr> typeArgs;
                        if (expected) {
                            if (const auto* named =
                                    std::get_if<NamedType>(&resolve(expected)->kind)) {
                                typeArgs = named->typeArgs;
                            }
                        }
                        const auto arity = m_declaredTypeArity.find(record);
                        const bool generic =
                            arity != m_declaredTypeArity.end() && arity->second > 0;
                        for (const auto& name : order->second) {
                            const auto field = fields->second.find(name);
                            TypePtr type = field == fields->second.end() ? nullptr : field->second;
                            if (type && generic) {
                                // A parameter slot means nothing without the
                                // scrutinee's arguments.
                                type = typeArgs.empty()
                                           ? nullptr
                                           : substituteInterfaceGenerics(type, typeArgs);
                            }
                            recordPayloads.push_back(type);
                        }
                    }
                }
                for (size_t i = 0; i < node.args.size(); ++i) {
                    if (!node.args[i]) {
                        continue;
                    }
                    TypePtr payload;
                    if (i < recordPayloads.size()) {
                        payload = recordPayloads[i];
                    }
                    const int slot =
                        declaration && i < declaration->slots.size() ? declaration->slots[i] : -1;
                    if (slot >= 0 && expected) {
                        // A payload that IS a type parameter takes its type from
                        // the scrutinee. The scrutinee's shape varies: `Result<A,
                        // B>` carries type arguments, but `A?` is an OptionalType
                        // and `[A]` a ListType, neither of which has any. The
                        // declared parameter name must NOT be used as a fallback
                        // here — doing that bound `Just(c)`'s `c` to the literal
                        // `A` and broke the prelude (`parsing.kex` charWhen).
                        const auto scrutinee = resolve(expected);
                        const auto index = static_cast<size_t>(slot);
                        if (const auto* named = std::get_if<NamedType>(&scrutinee->kind);
                            named && index < named->typeArgs.size()) {
                            payload = named->typeArgs[index];
                        } else if (const auto* optional =
                                       std::get_if<OptionalType>(&scrutinee->kind);
                                   optional && index == 0) {
                            payload = optional->inner;
                        } else if (const auto* list = std::get_if<ListType>(&scrutinee->kind);
                                   list && index == 0) {
                            payload = list->element;
                        }
                    } else if (slot < 0 && declaration && i < declaration->payloadTypes.size()) {
                        // Only a CONCRETE declared payload. A type-parameter
                        // payload's declared type is the placeholder the ADT was
                        // registered with — one variable for the whole program —
                        // so reading it bound every such pattern to whatever some
                        // unrelated use had unified it with: `let Just(i) = ...`
                        // came out `Char` in the merged prelude (kexhq/kex#249).
                        // Re-read now that every declaration is registered: read
                        // at registration, `(Atom, [String])` kept `Atom` and
                        // `String` as unresolved names, which matched no Atom or
                        // String once a value was compared with it.
                        payload = declaredPayload(*declaration, i);
                        if (const auto* named =
                                expected ? std::get_if<NamedType>(&expected->kind) : nullptr;
                            payload && named) {
                            payload = substituteInterfaceGenerics(payload, named->typeArgs);
                        }
                    }
                    // The built-in carriers come from the prelude interface, not a
                    // local declaration, so they have no slot above. Left untyped,
                    // `Just(item)` bound a fresh variable that unified with anything:
                    // `wantsInteger(item)` on a `String?` passed, and `item.path`
                    // latched onto an imported `path` function instead of the
                    // record's field (#328).
                    if (!payload && expected) {
                        const auto scrutinee = resolve(expected);
                        if (const auto* optional = std::get_if<OptionalType>(&scrutinee->kind);
                            optional && node.name == kex::names::kJustConstructor && i == 0) {
                            payload = optional->inner;
                        } else if (const auto* named = std::get_if<NamedType>(&scrutinee->kind);
                                   named && named->name == kex::names::kResultType &&
                                   named->typeArgs.size() == 2 && i == 0 &&
                                   (node.name == kex::names::kOkConstructor ||
                                    node.name == kex::names::kErrorConstructor)) {
                            payload =
                                named->typeArgs[node.name == kex::names::kOkConstructor ? 0 : 1];
                        }
                    }
                    bindPatternVars(*node.args[i], payload);
                }
            } else if constexpr (std::is_same_v<T, ast::RecordPattern>) {
                expected = expected ? mergedApplications(expected) : nullptr;
                const std::unordered_map<std::string, TypePtr>* fields = nullptr;
                // A named record pattern (`Foo { x }`) pins the record type itself,
                // so resolve field types from the declared type regardless of what
                // the scrutinee was inferred to be. Fall back to `expected` for the
                // anonymous `{ x }` form.
                if (!node.typeName.empty()) {
                    const auto record = resolveRecordName(node.typeName);
                    m_recordPatterns[&node] = record;
                    if (auto found = m_recordFields.find(record); found != m_recordFields.end()) {
                        fields = &found->second;
                    }
                } else if (expected) {
                    if (auto* named = std::get_if<NamedType>(&expected->kind)) {
                        if (auto found = findRecordFields(*named); found != m_recordFields.end()) {
                            fields = &found->second;
                        }
                    }
                }
                for (const auto& field : node.fields) {
                    TypePtr fieldType;
                    if (fields) {
                        if (auto found = fields->find(field.name); found != fields->end()) {
                            fieldType = found->second;
                            // `a : T` of a `Pair<Integer>` is an Integer.
                            if (const auto* named =
                                    expected ? std::get_if<NamedType>(&expected->kind) : nullptr) {
                                fieldType = substituteInterfaceGenerics(fieldType, named->typeArgs);
                            }
                        }
                    }
                    if (field.pattern) {
                        bindPatternVars(**field.pattern, fieldType);
                    } else if (!field.isStringKey) {
                        // `var Point { x, y } = p` binds them for reassignment.
                        defineVar(
                            field.name, fieldType ? fieldType : freshTypeVar(),
                            {.isVar = m_patternBindsVar});
                    }
                }
            } else if constexpr (std::is_same_v<T, ast::ListPattern>) {
                TypePtr elementType;
                if (expected) {
                    if (auto* list = std::get_if<ListType>(&expected->kind)) {
                        elementType = list->element;
                    } else if (auto* primitive = std::get_if<PrimitiveType>(&expected->kind);
                               primitive && primitive->kind == PrimitiveType::String) {
                        // A String taken apart into its characters: its elements
                        // are Chars, and the tail (bound to `expected` below) is
                        // the rest of the String.
                        m_stringPatterns.insert(&pat);
                        elementType = Type::charT();
                    }
                }
                for (const auto& elem : node.elements) {
                    if (elem) {
                        bindPatternVars(*elem, elementType);
                    }
                }
                if (node.rest) {
                    bindPatternVars(**node.rest, expected);
                }
            } else if constexpr (std::is_same_v<T, ast::TuplePattern>) {
                // A distinct type over a tuple comes apart as that tuple: `let (x,
                // y) = position` gives the Integers, not unknowns (kexhq/kex#1136).
                // Only a whole value of it is kept from standing in for another.
                const auto shape = expected ? resolve(distinctBacking(expected)) : nullptr;
                const TupleType* tuple = shape ? std::get_if<TupleType>(&shape->kind) : nullptr;
                TypePtr matched;
                if (shape && std::holds_alternative<UnionType>(shape->kind)) {
                    matched = tupleMembersMatched(node, pat.location, shape);
                    tuple = matched ? std::get_if<TupleType>(&matched->kind) : nullptr;
                }
                // `let (a, b) = (1, 2, 3)` matches nothing: BEAM raised a pattern
                // mismatch, and the walker bound the first two and dropped the
                // third (kexhq/kex#767).
                if (tuple && tuple->elements.size() != node.elements.size()) {
                    error(
                        diag::Code::TuplePatternArity, pat.location,
                        {{"count", std::to_string(tuple->elements.size())},
                         {"given", std::to_string(node.elements.size())},
                         {"type", typeToString(expected)}});
                }
                // `let (a, b) = 1`, or `{ |(a, b)| a }` over a list of Integers,
                // was accepted and failed only when it ran: the walker with an
                // undefined `a`, BEAM with a badmatch.
                // A record is no tuple either: `let (w, _) = generator` with a
                // Random.Generator left `w` undefined on the walker, and BEAM, whose
                // records are tuples, bound it to a field.
                if (expected && isNeverTuple(expected)) {
                    error(
                        diag::Code::TuplePatternNeverMatches, pat.location,
                        {{"type", typeToString(expected)}});
                }
                for (size_t i = 0; i < node.elements.size(); ++i) {
                    if (node.elements[i]) {
                        bindPatternVars(
                            *node.elements[i],
                            tuple && i < tuple->elements.size() ? tuple->elements[i] : nullptr);
                    }
                }
            } else if constexpr (std::is_same_v<T, ast::RangePattern>) {
                // On a Range, (x..y) takes it apart into its bounds. On a number
                // or a Char it asks whether the value is in the range, both ends
                // included: `1..5 =>` on an Integer (kexhq/kex#880), whose
                // bounds are then literals, or `_` for no bound. On anything
                // else it never matches.
                const auto* named = expected ? std::get_if<NamedType>(&expected->kind) : nullptr;
                const bool range = named && named->name == kex::names::kRangeType;
                const auto* primitive =
                    expected ? std::get_if<PrimitiveType>(&expected->kind) : nullptr;
                const bool member = expected && !range &&
                                    ((primitive && primitive->kind == PrimitiveType::Char) ||
                                     isNumericType(expected));
                const bool otherNamed = named && !range &&
                                        (m_adtVariants.contains(named->name) ||
                                         findRecordFields(*named) != m_recordFields.end());
                if (member) {
                    for (const auto* side : {&node.start, &node.end}) {
                        if (!*side) {
                            continue;
                        }
                        const auto& kind = (**side).kind;
                        if (!std::holds_alternative<ast::LiteralPattern>(kind) &&
                            !std::holds_alternative<ast::WildcardPattern>(kind)) {
                            error(
                                diag::Code::RangeMembershipBound, (**side).location,
                                {{"type", typeToString(expected)}});
                            continue;
                        }
                        // A literal of another kind is refused as it is anywhere.
                        bindPatternVars(**side, expected);
                    }
                    return;
                }
                if (expected &&
                    (primitive || std::holds_alternative<ListType>(expected->kind) ||
                     std::holds_alternative<MapType>(expected->kind) ||
                     std::holds_alternative<TupleType>(expected->kind) ||
                     std::holds_alternative<FuncType>(expected->kind) ||
                     std::holds_alternative<RecordType>(expected->kind) || otherNamed)) {
                    error(
                        diag::Code::RangePatternNeverMatches, pat.location,
                        {{"type", typeToString(expected)}});
                }
                const auto bound =
                    range && !named->typeArgs.empty() ? named->typeArgs.front() : nullptr;
                if (node.start) {
                    bindPatternVars(*node.start, bound);
                }
                if (node.end) {
                    bindPatternVars(*node.end, bound);
                }
            } else if constexpr (std::is_same_v<T, ast::LiteralPattern>) {
                // A literal of another kind than a primitive scrutinee never
                // matches: `"one" =>` in a match on an Integer was accepted and
                // only the fallback arm ever ran (kexhq/kex#773). Integer and
                // Float literals match each other's values (docs/language-spec.md
                // §23.6), and anything still open is left alone.
                const auto* scrutinee =
                    expected ? std::get_if<PrimitiveType>(&expected->kind) : nullptr;
                std::optional<PrimitiveType::Kind> literal;
                switch (node.literal.type) {
                    case TokenType::String: literal = PrimitiveType::String; break;
                    case TokenType::Char: literal = PrimitiveType::Char; break;
                    case TokenType::Atom: literal = PrimitiveType::Atom; break;
                    case TokenType::True:
                    case TokenType::False: literal = PrimitiveType::Bool; break;
                    case TokenType::Integer:
                    case TokenType::Float: literal = PrimitiveType::Integer; break;
                    default: break;
                }
                const auto shown =
                    node.literal.type == TokenType::String ? "\"" + node.literal.value + "\""
                    : node.literal.type == TokenType::Atom && !node.literal.value.starts_with(":")
                        ? ":" + node.literal.value
                        : node.literal.value;
                const bool scrutineeIsNumber = expected && isNumericType(expected);
                const bool literalIsNumber = literal == PrimitiveType::Integer;
                const bool knownScrutinee =
                    scrutinee ||
                    (expected && std::holds_alternative<SizedFloatType>(expected->kind));
                if (literal && knownScrutinee && literalIsNumber != scrutineeIsNumber) {
                    error(
                        diag::Code::LiteralPatternNeverMatches, pat.location,
                        {{"literal", shown}, {"type", typeToString(expected)}});
                } else if (
                    literal && scrutinee && !literalIsNumber && scrutinee->kind != *literal &&
                    // A Char against a String, as `==` leaves it (checkNeverEqual).
                    !((*literal == PrimitiveType::Char || *literal == PrimitiveType::String) &&
                      (scrutinee->kind == PrimitiveType::Char ||
                       scrutinee->kind == PrimitiveType::String))) {
                    error(
                        diag::Code::LiteralPatternNeverMatches, pat.location,
                        {{"literal", shown}, {"type", typeToString(expected)}});
                }
            }
            // WildcardPattern introduces nothing.
        },
        pat.kind);
}

auto TypeChecker::bindDestructuredPattern(const ast::Pattern& pat, const TypePtr& valueType)
    -> void {
    checkPatternArity(pat);
    // Reject constructor mismatches early, e.g.
    //   let Ok(v) = parsePrefix(...)   when parsePrefix returns Optional
    //   let Just(v) = parse(...)       when parse returns Result
    bool mismatchReported = false;
    if (auto* cp = std::get_if<ast::ConstructorPattern>(&pat.kind)) {
        auto resolved = resolve(valueType);
        if (isUndetermined(resolved))
            ; // permissive — can't determine the type at compile time
        else if (
            cp->name == kex::names::kJustConstructor &&
            !std::holds_alternative<OptionalType>(resolved->kind)) {
            error(
                diag::Code::DestructureConstructorMismatch, pat.location,
                {{"name", "Just"}, {"expected", "Optional"}, {"actual", typeToString(resolved)}});
            mismatchReported = true;
        } else if (
            cp->name == kex::names::kOkConstructor || cp->name == kex::names::kErrorConstructor) {
            if (auto* nt = std::get_if<NamedType>(&resolved->kind)) {
                if (nt->name != kex::names::kResultType) {
                    error(
                        diag::Code::DestructureConstructorMismatch, pat.location,
                        {{"name", cp->name},
                         {"expected", "Result"},
                         {"actual", typeToString(resolved)}});
                    mismatchReported = true;
                }
            } else {
                error(
                    diag::Code::DestructureConstructorMismatch, pat.location,
                    {{"name", cp->name},
                     {"expected", "Result"},
                     {"actual", typeToString(resolved)}});
                mismatchReported = true;
            }
        }
    }
    // With the value's type, as a `match` arm gets its subject's:
    // bound without it, `let Just(i) = Just(2)` typed `i` from
    // the constructor's declared payload instead (kexhq/kex#249).
    // Not after a mismatch already reported above, which the
    // owner check inside would only report a second time.
    bindPatternVars(pat, mismatchReported ? nullptr : valueType);
}

auto TypeChecker::checkTopLevel(const ast::TopLevelItem& item) -> void {
    std::visit(
        [this](const auto& node) {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<ast::ModuleDef>>) {
                checkModule(*node);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::FunctionDef>>) {
                checkFunctionDef(*node);
                if (const auto own = m_functionSignatures.find(node.get());
                    own != m_functionSignatures.end()) {
                    rejectRedefinedImports(*node, own->second);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::MakeDef>>) {
                checkMakeDef(*node);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::TraitDef>>) {
                if (node) {
                    checkTraitDef(*node);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::MainBlock>>) {
                checkMainBlock(*node);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::UsingBlock>>) {
                checkUsingBlock(*node);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::RecordDef>>) {
                checkRecordDef(*node);
            }
        },
        item);
}

auto TypeChecker::checkModule(const ast::ModuleDef& mod) -> void {
    auto previousModulePath = m_currentModulePath;
    const bool previousInFileModule =
        std::exchange(m_inFileModule, m_inFileModule || mod.fileModule);
    m_currentModulePath =
        previousModulePath.empty() || mod.name.rfind(previousModulePath + ".", 0) == 0
            ? mod.name
            : previousModulePath + "." + mod.name;
    // A file module is a unit of its own. What the program importing it binds
    // at its top level (`let shared = [1, 2]`, without a type) is not in its
    // scope: seen there, it took the place of the module's private `shared`
    // (kexhq/kex#1438).
    const bool ownUnit = mod.fileModule && !previousInFileModule;
    auto importerScopes = ownUnit ? std::exchange(m_scopeStack, {}) : std::vector<TypeEnv>{};
    pushScope();
    // A function or constant of the module, declared below one that reads it,
    // is checked first, as at the top level: checked in source order, its
    // result was still open where it was read, so `at % STEP` met `N` and was
    // refused, and `size(STEP)` with a String parameter passed
    // (kexhq/kex#1448).
    std::unordered_map<std::string, std::vector<const ast::FunctionDef*>> functions;
    const auto addFunction = [&](const ast::FunctionDef* def) {
        if (def) {
            functions[def->name].push_back(def);
        }
    };
    for (const auto& item : mod.body) {
        if (const auto* def = std::get_if<std::unique_ptr<ast::FunctionDef>>(&item)) {
            addFunction(def->get());
        } else if (const auto* block = std::get_if<std::unique_ptr<ast::VisibilityBlock>>(&item);
                   block && *block) {
            for (const auto& visible : (*block)->items) {
                if (const auto* member = std::get_if<std::unique_ptr<ast::FunctionDef>>(&visible)) {
                    addFunction(member->get());
                }
            }
        }
    }
    // The module's own members come before what the code around it binds
    // under their names: the program's untyped `let step = 5` is a variable
    // in an outer scope, and a variable shadows every function of its name,
    // so Grid's own `step` lost to it (kexhq/kex#1476). Set aside while the
    // module is checked, as the backends read the module's member there.
    struct Hidden {
        std::size_t scope;
        std::string name;
        TypePtr type;
        TypeEnv::Binding binding;
    };
    std::vector<Hidden> hidden;
    for (std::size_t i = 0; i + 1 < m_scopeStack.size(); ++i) {
        for (const auto& [name, _] : functions) {
            if (auto taken = m_scopeStack[i].take(name)) {
                hidden.push_back({i, name, std::move(taken->first), std::move(taken->second)});
            }
        }
    }
    std::unordered_set<const ast::FunctionDef*> checked;
    std::unordered_set<std::string> visiting;
    std::function<void(const ast::Expr&, std::set<std::string>&)> readNames =
        [&](const ast::Expr& e, std::set<std::string>& out) {
            if (const auto* call = std::get_if<ast::FunctionCall>(&e.kind)) {
                out.insert(call->name);
            } else if (const auto* function = std::get_if<ast::DotCall>(&e.kind)) {
                out.insert(function->name);
            } else if (const auto* id = std::get_if<ast::Identifier>(&e.kind)) {
                out.insert(id->name);
            } else if (const auto* constant = std::get_if<ast::UpperIdentifier>(&e.kind)) {
                out.insert(constant->name);
            }
            ast::forEachChild(e, [&](const ast::ExprPtr& child) { readNames(*child, out); });
        };
    std::function<void(const std::string&)> checkWithCallees = [&](const std::string& name) {
        const auto found = functions.find(name);
        // A function on the way to itself (mutual recursion) keeps its
        // provisional type, as at the top level.
        if (found == functions.end() || !visiting.insert(name).second) {
            return;
        }
        std::set<std::string> reads;
        for (const auto* def : found->second) {
            for (const auto& clause : def->clauses) {
                for (const auto& expr : clause.body) {
                    if (expr) {
                        readNames(*expr, reads);
                    }
                }
            }
        }
        reads.erase(name);
        for (const auto& read : reads) {
            checkWithCallees(read);
        }
        for (const auto* def : found->second) {
            if (checked.insert(def).second) {
                checkFunctionDef(*def);
            }
        }
    };
    const auto checkModuleFunction = [&](const ast::FunctionDef* def) {
        if (def && !checked.count(def)) {
            checkWithCallees(def->name);
            if (checked.insert(def).second) {
                checkFunctionDef(*def);
            }
        }
    };
    for (const auto& item : mod.body) {
        std::visit(
            [&](const auto& node) {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, std::unique_ptr<ast::FunctionDef>>) {
                    checkModuleFunction(node.get());
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::MakeDef>>) {
                    checkMakeDef(*node);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::TraitDef>>) {
                    if (node) {
                        checkTraitDef(*node);
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::ModuleDef>>) {
                    checkModule(*node);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::UsingBlock>>) {
                    checkUsingBlock(*node);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::RecordDef>>) {
                    checkRecordDef(*node);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::VisibilityBlock>>) {
                    if (!node) {
                        return;
                    }
                    for (const auto& visible : node->items) {
                        std::visit(
                            [&](const auto& member) {
                                using M = std::decay_t<decltype(member)>;
                                if constexpr (std::is_same_v<
                                                  M, std::unique_ptr<ast::FunctionDef>>) {
                                    checkModuleFunction(member.get());
                                } else if constexpr (std::is_same_v<
                                                         M, std::unique_ptr<ast::MakeDef>>) {
                                    if (member) {
                                        checkMakeDef(*member);
                                    }
                                } else if constexpr (std::is_same_v<
                                                         M, std::unique_ptr<ast::UsingBlock>>) {
                                    if (member) {
                                        checkUsingBlock(*member);
                                    }
                                } else if constexpr (std::is_same_v<
                                                         M, std::unique_ptr<ast::RecordDef>>) {
                                    if (member) {
                                        checkRecordDef(*member);
                                    }
                                }
                            },
                            visible);
                    }
                }
            },
            item);
    }
    popScope();
    for (auto& outer : hidden) {
        m_scopeStack[outer.scope].set(outer.name, std::move(outer.type), outer.binding);
    }
    if (ownUnit) {
        m_scopeStack = std::move(importerScopes);
    }
    m_currentModulePath = std::move(previousModulePath);
    m_inFileModule = previousInFileModule;
}

auto TypeChecker::checkRecordDef(const ast::RecordDef& def) -> void {
    std::unordered_map<std::string, TypePtr> generics;
    for (const auto& name : def.typeParams) {
        generics.emplace(name, freshTypeVar());
    }
    for (const auto& field : def.fields) {
        if (!field.type || !field.defaultValue || !*field.defaultValue) {
            continue;
        }
        auto declared = resolveTypeExpr(*field.type, generics);
        auto actual = resolve(inferExpr(**field.defaultValue));
        if (!std::holds_alternative<UnknownType>(actual->kind) &&
            !std::holds_alternative<TypeVar>(actual->kind) && !argMatchesParam(actual, declared) &&
            !literalCoercesTo(**field.defaultValue, declared)) {
            typeMismatch((*field.defaultValue)->location, declared, actual);
        }
        settleLiterals(**field.defaultValue, declared);
    }
}

auto TypeChecker::checkUsingBlock(const ast::UsingBlock& block) -> void {
    ImportSelection selection;
    selection.module += block.module.dotted();
    selection.onlyNames = block.onlyNames;
    selection.exceptNames = block.exceptNames;
    selection.alias = block.alias;
    selection.location = block.location;
    if (block.body.empty()) {
        if (!m_importScopeStack.empty()) {
            pushImport(std::move(selection));
        }
        return;
    }
    pushScope();
    pushImport(std::move(selection));
    inferBody(block.body);
    popScope();
}

auto TypeChecker::refuseRepeatedParameters(
    const std::vector<std::pair<std::string, SourceLocation>>& names) -> void {
    std::unordered_set<std::string> seen;
    for (const auto& [name, where] : names) {
        if (name != "_" && !seen.insert(name).second) {
            error(diag::Code::RepeatedParameter, where, {{"name", name}});
        }
    }
}

auto TypeChecker::valueTestOf(const ast::TypeExpr& type) const -> ValueTestPtr {
    if (const auto made = m_valueTests.find(&type); made != m_valueTests.end()) {
        return made->second;
    }
    const auto written = m_writtenTypes.find(&type);
    if (written == m_writtenTypes.end()) {
        return nullptr;
    }
    std::map<std::string, bool> open;
    return m_valueTests.emplace(&type, valueTestFor(written->second, open)).first->second;
}

// `open` holds the aliases and distinct types being tested around this one, by
// their type as printed, each with whether it was met again inside.
auto TypeChecker::valueTestFor(const TypePtr& type, std::map<std::string, bool>& open) const
    -> ValueTestPtr {
    const auto made = [](ValueTest test) { return std::make_shared<const ValueTest>(test); };
    const auto named = [&](std::string name) {
        return made({.kind = ValueTestKind::Named, .name = std::move(name)});
    };
    if (!type) {
        return made({});
    }
    const auto all = [&](ValueTestKind kind, const std::vector<TypePtr>& types) {
        ValueTest test{.kind = kind};
        for (const auto& member : types) {
            test.members.push_back(valueTestFor(member, open));
        }
        return made(std::move(test));
    };
    // `Number` and `Float` are the language's own, carried as constraints; a
    // declared trait any type may implement.
    if (const auto* constrained = std::get_if<ConstrainedType>(&type->kind);
        constrained && isPrimitiveTypeName(constrained->traitName)) {
        return named(constrained->traitName);
    }
    if (!declaredTraitOf(type).empty()) {
        return made({});
    }
    // An alias and a distinct type are what stands behind them.
    if (std::holds_alternative<NamedType>(type->kind)) {
        auto behind = aliasedType(type);
        if (!behind) {
            behind = distinctBacking(type);
        }
        if (behind && !typesEqual(behind, type)) {
            const auto key = typeToString(type);
            if (const auto around = open.find(key); around != open.end()) {
                around->second = true;
                return made({.kind = ValueTestKind::Again, .name = key});
            }
            open.emplace(key, false);
            auto test = valueTestFor(behind, open);
            const bool again = open.at(key);
            open.erase(key);
            if (!again) {
                return test;
            }
            auto labelled = *test;
            labelled.label = key;
            return made(std::move(labelled));
        }
    }
    return std::visit(
        [&](const auto& kind) -> ValueTestPtr {
            using T = std::decay_t<decltype(kind)>;
            if constexpr (std::is_same_v<T, PrimitiveType>) {
                switch (kind.kind) {
                    case PrimitiveType::Integer: return named("Integer");
                    case PrimitiveType::Char: return named("Char");
                    case PrimitiveType::String: return named("String");
                    case PrimitiveType::Bool: return named("Bool");
                    case PrimitiveType::Atom: return named("Atom");
                    case PrimitiveType::Void: return named("Void");
                }
                return made({});
            } else if constexpr (std::is_same_v<T, SizedIntType>) {
                return made(
                    {.kind = ValueTestKind::SizedInteger,
                     .bits = kind.bits,
                     .isSigned = kind.isSigned});
            } else if constexpr (std::is_same_v<T, SizedFloatType>) {
                return named("Float");
            } else if constexpr (std::is_same_v<T, NamedType>) {
                return made(
                    {.kind = ValueTestKind::Named,
                     .name = kind.name,
                     .inModule = m_moduleTypeIdentities.contains(kind.name)});
            } else if constexpr (std::is_same_v<T, ListType>) {
                return all(ValueTestKind::List, {kind.element});
            } else if constexpr (std::is_same_v<T, MapType>) {
                return all(ValueTestKind::Map, {kind.key, kind.value});
            } else if constexpr (std::is_same_v<T, TupleType>) {
                return all(ValueTestKind::Tuple, kind.elements);
            } else if constexpr (std::is_same_v<T, OptionalType>) {
                return all(ValueTestKind::Optional, {kind.inner});
            } else if constexpr (std::is_same_v<T, RecordType>) {
                ValueTest test{.kind = ValueTestKind::Record};
                for (const auto& [name, field] : kind.fields) {
                    test.fields.push_back(name);
                    test.members.push_back(valueTestFor(field, open));
                }
                return made(std::move(test));
            } else if constexpr (std::is_same_v<T, UnionType>) {
                return all(ValueTestKind::Union, kind.members);
            } else if constexpr (std::is_same_v<T, IntersectionType>) {
                return all(ValueTestKind::Intersection, kind.members);
            } else if constexpr (std::is_same_v<T, FuncType>) {
                return made(
                    {.kind = ValueTestKind::Function,
                     .arity = static_cast<std::int64_t>(takenArguments(kind))});
            } else {
                return made({});
            }
        },
        type->kind);
}

// Each clause's declared parameter types, null where it declares none: written
// on it, or in the contract above it. One name of a type variable is one
// variable in every clause.
auto TypeChecker::declaredParameterTypes(
    const ast::FunctionDef& def, const std::vector<const Signature*>& contracts)
    -> std::vector<std::vector<TypePtr>> {
    std::vector<std::vector<TypePtr>> written(def.clauses.size());
    auto generics = m_currentMakeTargetVars;
    for (size_t ci = 0; ci < def.clauses.size(); ++ci) {
        const auto& params = def.clauses[ci].params;
        for (size_t pi = 0; pi < params.size(); ++pi) {
            TypePtr type;
            if (params[pi].type && *params[pi].type) {
                type = resolve(resolveTypeExpr(**params[pi].type, generics));
            } else if (ci < contracts.size() && pi < contracts[ci]->params.size()) {
                type = resolve(contracts[ci]->params[pi]);
            }
            written[ci].push_back(std::move(type));
        }
    }
    return written;
}

// `let f(x: Integer) = 2` after `let f(x: Integer) = 1`: a clause whose
// parameters an earlier one takes with the same types and nothing but names, so
// every call it could answer the earlier one answers first. A function clause
// has no guard, so names alone take every value (kexhq/kex#1378). One with
// another result type is KEXET-0527's, and two untyped clauses under different
// signature lines are different overloads.
auto TypeChecker::refuseShadowedClauses(
    const ast::FunctionDef& def, const std::function<bool(size_t, size_t)>& sameTypes) -> void {
    const auto takesAnything = [](const ast::Param& param) {
        return !param.pattern || !*param.pattern ||
               std::holds_alternative<ast::VarPattern>((*param.pattern)->kind) ||
               std::holds_alternative<ast::WildcardPattern>((*param.pattern)->kind);
    };
    const auto writtenResult = [&](const ast::FunctionClause& clause) -> TypePtr {
        auto generics = m_currentMakeTargetVars;
        return clause.returnAnnotation && *clause.returnAnnotation
                   ? resolve(resolveTypeExpr(**clause.returnAnnotation, generics))
                   : nullptr;
    };
    const auto writesTypes = [](const ast::FunctionClause& clause) {
        return std::ranges::all_of(
            clause.params, [](const ast::Param& param) { return param.type && *param.type; });
    };
    const auto shadows = [&](size_t earlier, size_t later) {
        const auto& first = def.clauses[earlier];
        const auto& second = def.clauses[later];
        if (first.refusedGuard || !std::ranges::all_of(first.params, takesAnything) ||
            !sameTypes(earlier, later) ||
            (first.signature != second.signature && !(writesTypes(first) && writesTypes(second)))) {
            return false;
        }
        const auto one = writtenResult(first);
        const auto other = writtenResult(second);
        return one && other ? typesEqual(one, other) : !one && !other;
    };
    for (size_t later = 1; later < def.clauses.size(); ++later) {
        for (size_t earlier = 0; earlier < later; ++earlier) {
            if (shadows(earlier, later)) {
                error(
                    diag::Code::ClauseNeverRuns, def.clauses[later].location,
                    {{"name", def.name},
                     {"line", std::to_string(def.clauses[earlier].location.line)}});
                break;
            }
        }
    }
}

// Which clauses of `def` are one overload, and whether a value can choose
// between the overloads. Decided here for both backends and for interfaces, on
// the types themselves: `Alpha.Conn` and `Beta.Conn` are two, a type and its
// alias one.
auto TypeChecker::decideOverloads(
    const ast::FunctionDef& def, const std::vector<std::vector<TypePtr>>& written) -> void {
    m_inseparableOverloads.erase(&def);
    if (def.clauses.size() < 2) {
        return;
    }
    const auto declares = [&](size_t clause) {
        return std::ranges::any_of(
            written[clause], [](const TypePtr& type) { return type != nullptr; });
    };
    const auto everyParameter = [&](size_t left, size_t right, const auto& test) {
        return std::ranges::equal(written[left], written[right], [&](const auto& a, const auto& b) {
            return a && b ? test(a, b) : !a && !b;
        });
    };
    const auto sameTypes = [&](size_t left, size_t right) {
        return everyParameter(
            left, right, [&](const auto& a, const auto& b) { return typesEqual(a, b); });
    };
    refuseShadowedClauses(def, sameTypes);
    // Each overload by the first clause that declares its types.
    std::vector<size_t> overloads;
    for (size_t ci = 0; ci < def.clauses.size(); ++ci) {
        if (declares(ci) &&
            std::ranges::none_of(overloads, [&](size_t known) { return sameTypes(known, ci); })) {
            overloads.push_back(ci);
        }
    }
    if (overloads.size() < 2) {
        return;
    }
    // Any type can implement a trait, so a value never says it is not one.
    const bool byTrait = std::ranges::any_of(overloads, [&](size_t clause) {
        return std::ranges::any_of(written[clause], [&](const TypePtr& type) {
            return type && !declaredTraitOf(type).empty();
        });
    });
    const auto inseparable = [&](size_t left, size_t right) {
        return !written[left].empty() && std::ranges::all_of(written[left], [](const auto& type) {
            return type != nullptr;
        }) && everyParameter(left, right, [&](const auto& a, const auto& b) {
            return sameAtRunTime(a, b);
        });
    };
    bool any = byTrait;
    for (size_t i = 0; i < overloads.size() && !any; ++i) {
        for (size_t j = i + 1; j < overloads.size() && !any; ++j) {
            any = inseparable(overloads[i], overloads[j]);
        }
    }
    if (!any) {
        return;
    }
    // Each with the untyped cases of its arity (`repeat(0)` beside
    // `repeat(n: Integer)`), in source order.
    auto& groups = m_inseparableOverloads[&def];
    for (const auto overload : overloads) {
        auto& clauses = groups.emplace_back();
        for (size_t ci = 0; ci < def.clauses.size(); ++ci) {
            const bool ownCase = !declares(ci) && written[ci].size() == written[overload].size();
            if (ownCase || (declares(ci) && sameTypes(overload, ci))) {
                clauses.push_back(&def.clauses[ci]);
            }
        }
    }
}

// The `make` block's functions of one name that no value tells apart: every
// parameter of a clause of one is, at run time, that of a clause of the other.
// Two that take the same types are one overload in pieces, and their patterns
// choose.
auto TypeChecker::noteRivalFunctions() -> void {
    const auto meet = [&](const std::vector<TypePtr>& left, const std::vector<TypePtr>& right) {
        const auto every = [&](const auto& test) {
            return std::ranges::equal(
                left, right, [&](const auto& a, const auto& b) { return a && b && test(a, b); });
        };
        return every([&](const auto& a, const auto& b) { return sameAtRunTime(a, b); }) &&
               !every([&](const auto& a, const auto& b) { return typesEqual(a, b); });
    };
    for (const auto& [function, types] : m_makeFunctionTypes) {
        for (const auto& [other, otherTypes] : m_makeFunctionTypes) {
            if (function == other || function->name != other->name) {
                continue;
            }
            if (std::ranges::any_of(types, [&](const auto& left) {
                    return std::ranges::any_of(
                        otherTypes, [&](const auto& right) { return meet(left, right); });
                })) {
                m_rivalFunctions[function].push_back(other);
            }
        }
    }
}

// A default belongs to a function with one body. Clauses share their
// parameters, so in `let g(0, _)` beside `let g(n, by = 2)` nothing says which
// clause a call of `g(0)` takes the default from: the interpreter ran the
// second and BEAM the first (kexhq/kex#1333). An overload keeps its defaults:
// the written types say which one a call means.
auto TypeChecker::checkClauseDefaults(
    const ast::FunctionDef& def, const std::vector<std::vector<TypePtr>>& written) -> void {
    const auto takesDefault = [](const ast::Param& param) {
        return param.defaultValue && *param.defaultValue;
    };
    if (def.clauses.size() < 2 ||
        std::ranges::none_of(def.clauses, [&](const ast::FunctionClause& clause) {
            return std::ranges::any_of(clause.params, takesDefault);
        })) {
        return;
    }
    const auto toldApart = [&](size_t left, size_t right) {
        const auto shared = std::min(written[left].size(), written[right].size());
        for (size_t pi = 0; pi < shared; ++pi) {
            const auto& one = written[left][pi];
            const auto& other = written[right][pi];
            if (!one || !other || typesEqual(one, other)) {
                continue;
            }
            // `[T]` beside `[U]` or `[Integer]` takes the same values.
            if ((!containsTypeVariable(one) && !containsTypeVariable(other)) ||
                (!argMatchesParam(one, other) && !argMatchesParam(other, one))) {
                return true;
            }
        }
        return false;
    };
    for (size_t ci = 0; ci < def.clauses.size(); ++ci) {
        bool alone = true;
        for (size_t other = 0; other < def.clauses.size(); ++other) {
            alone = alone && (other == ci || toldApart(ci, other));
        }
        if (alone) {
            continue;
        }
        for (const auto& param : def.clauses[ci].params) {
            if (takesDefault(param)) {
                error(
                    diag::Code::ClauseDefault, (*param.defaultValue)->location,
                    {{"name", def.name}, {"param", param.name.value_or("_")}});
            }
        }
    }
}

// A primitive or an Erlang function has no type here, so the result of a
// function declared Void that ends in one is Void only by that declaration.
// It is typed so, and a backend answers `()` rather than the `ok` or `true`
// the call gives (kexhq/kex#1411).
auto TypeChecker::settleVoidResult(const ast::Expr& result) -> void {
    const auto last = [&](const std::vector<ast::ExprPtr>& body) {
        if (!body.empty() && body.back()) {
            settleVoidResult(*body.back());
        }
    };
    if (const auto* match = std::get_if<ast::MatchExpr>(&result.kind)) {
        for (const auto& arm : match->clauses) {
            if (arm.body) {
                settleVoidResult(*arm.body);
            }
        }
    } else if (const auto* conditional = std::get_if<ast::IfExpr>(&result.kind)) {
        last(conditional->thenBody);
        for (const auto& [condition, body] : conditional->elifs) {
            last(body);
        }
        if (conditional->elseBody) {
            last(*conditional->elseBody);
        }
    } else if (const auto* guarded = std::get_if<ast::TrailingIf>(&result.kind)) {
        if (guarded->expr) {
            settleVoidResult(*guarded->expr);
        }
    } else if (const auto* block = std::get_if<ast::BlockExpr>(&result.kind)) {
        last(block->body);
    } else if (std::holds_alternative<ast::DotCall>(result.kind)) {
        const auto typed = m_typeMap.find(&result);
        if (typed == m_typeMap.end() ||
            std::holds_alternative<UnknownType>(resolve(typed->second)->kind)) {
            m_typeMap[&result] = Type::voidType();
        }
    }
}

auto TypeChecker::checkFunctionDef(const ast::FunctionDef& def) -> void {
    for (const auto& clause : def.clauses) {
        std::vector<std::pair<std::string, SourceLocation>> names;
        for (const auto& param : clause.params) {
            if (param.pattern && *param.pattern) {
                std::vector<std::string> bound;
                ast::collectPatternNames(**param.pattern, bound);
                for (auto& name : bound) {
                    names.emplace_back(std::move(name), (*param.pattern)->location);
                }
            } else if (param.name) {
                names.emplace_back(*param.name, param.location);
            }
        }
        refuseRepeatedParameters(names);
    }
    // A server's `starting` and `stopping` hooks: not messages, so they have no
    // result; `starting` takes nothing, `stopping` nothing or the StopCause.
    if (def.hook != ast::ServingHook::None) {
        const bool stopping = def.hook == ast::ServingHook::Stopping;
        for (const auto& clause : def.clauses) {
            if (clause.returnAnnotation && *clause.returnAnnotation) {
                error(
                    diag::Code::ServingHookResult, (*clause.returnAnnotation)->location,
                    {{"name", def.name}});
            }
            const bool causeOnly =
                stopping && clause.params.size() == 1 &&
                (!clause.params.front().type || !*clause.params.front().type ||
                 ast::typeText(**clause.params.front().type) == kex::names::kStopCauseType);
            if (!clause.params.empty() && !causeOnly) {
                error(
                    stopping ? diag::Code::StoppingHookParameters
                             : diag::Code::StartingHookParameters,
                    def.location);
            }
        }
    }
    noteClauseCoverage(def);
    for (const auto& clause : def.clauses) {
        m_definitionOfClause.emplace(&clause, &def);
    }
    // A function of a `make` for a trait takes its receiver's dictionary.
    if (m_currentMakeType) {
        if (auto trait = declaredTraitOf(m_currentMakeType); !trait.empty()) {
            m_makeTargetTraits[&def] = std::move(trait);
        }
    }
    auto savedDeclarationImports = m_declarationImports;
    if (auto imports = m_functionImports.find(&def); imports != m_functionImports.end()) {
        m_declarationImports = imports->second;
    }
    // Purity is scoped to the RECEIVER as well as the module: two types'
    // functions are not overloads of each other, so `FileHandle`'s pure `read`
    // and a `make Mock.Files` block's `foul read` are unrelated definitions
    // that merely share a name (kexhq/kex#143).
    //
    // `declarationKey` stays module-scoped: it looks up standalone
    // annotations, which are declared at module level and matched by name.
    const auto declarationKey = m_currentModulePath + "\n" + def.name;
    const auto purityKey =
        m_currentModulePath + "\n" +
        (m_inMakeBlock && m_currentMakeType ? typeToString(m_currentMakeType) + "."
                                            : std::string()) +
        def.name;
    if (auto [purity, inserted] = m_overloadPurity.emplace(purityKey, def.isFoul);
        !inserted && purity->second != def.isFoul) {
        auto location = def.location;
        if (def.isFoul) {
            location.column += 5; // point after `foul `, at the function name
        }
        error(diag::Code::OverloadPurityMismatch, location, {{"name", def.name}});
    }
    // The rule lowering's arity follows (ast::takesReceiverPattern): a literal
    // first parameter (`repeat(0)`) is an argument, not the receiver.
    const bool receiverIsFirstParam =
        m_inMakeBlock && !def.clauses.empty() && ast::takesReceiverPattern(def.clauses[0]);
    // A "declared" signature is one from a standalone TypeAnnotation
    // (`fact : Integer -> Integer`) — tracked in m_annotationDeclared.
    // Pre-registered provisional sigs (for forward-reference/recursion) are
    // in m_userSignatures but NOT in m_annotationDeclared, so they don't
    // affect param-type selection or return-type verification here.
    auto scopedDeclared = m_scopedDeclaredSignatures.find(declarationKey);
    // A function another unit reaches through the module's interface is
    // annotated (decision 1, §14 item 5): KexI carries its signature, not
    // its body. Only a module in a file other than the entry's is one.
    // A function the compiler generated (`__kexTemplate_…`) has no source to
    // annotate.
    if (!def.name.starts_with("__") && !m_inMakeBlock && !m_currentModulePath.empty() &&
        !def.isSlot && !def.clauses.empty() &&
        (def.clauses.front().hasParamList || !def.clauses.front().params.empty()) &&
        scopedDeclared == m_scopedDeclaredSignatures.end() &&
        !m_privateFreeFunctions.contains(declarationKey) &&
        (m_inFileModule ||
         (!m_entryFiles.empty() &&
          std::find(m_entryFiles.begin(), m_entryFiles.end(), std::string(def.location.file)) ==
              m_entryFiles.end()))) {
        std::string what;
        for (const auto& clause : def.clauses) {
            for (const auto& param : clause.params) {
                if (param.name && !param.pattern && !param.type && !param.signatureType) {
                    what = "its parameter `" + *param.name + "`";
                    break;
                }
            }
            if (what.empty() && !clause.returnAnnotation) {
                what = "its result";
            }
            if (!what.empty()) {
                break;
            }
        }
        if (!what.empty()) {
            error(
                diag::Code::ExportedFunctionUnannotated, def.location,
                {{"name", def.name}, {"module", m_currentModulePath}, {"what", what}});
        }
    }
    // `declarationKey` is module-scoped only, not receiver-scoped — a
    // standalone annotation for a free fn (or another make block's function)
    // sharing this name would otherwise claim a make function that has no
    // relation to it at all, e.g. a free `tag : String -> String` leaking
    // onto `make String`'s own `tag` and tripping a spurious arity-mismatch
    // warning downstream (#105). A make-block function's contract comes only
    // from its own receiver-matched signature (below, `makeDeclared`), never
    // from this module-scoped, receiver-blind lookup.
    auto* declared = [&]() -> const Signature* {
        if (m_inMakeBlock) {
            return nullptr;
        }
        if (scopedDeclared == m_scopedDeclaredSignatures.end()) {
            return nullptr;
        }
        // A lone declaration is still the contract even when its arity is
        // wrong; checkFunctionDef then emits the established annotation/body
        // diagnostics instead of silently treating it as unrelated.
        if (scopedDeclared->second.size() == 1) {
            return &scopedDeclared->second.front();
        }
        const auto arity = def.clauses.empty() ? size_t(0) : def.clauses.front().params.size();
        const Signature* match = nullptr;
        for (const auto& signature : scopedDeclared->second) {
            if (signature.params.size() != arity) {
                continue;
            }
            // Several same-arity contracts describe a runtime overload set
            // implemented by one permissive body (for example FS.File.open
            // by mode). No single contract may type that body; preserve all
            // call-site signatures without choosing one arbitrarily.
            if (match) {
                return nullptr;
            }
            match = &signature;
        }
        return match;
    }();
    // A binding written without a parameter list holds the function its
    // annotation describes: `doubled : Step -> Step` over `let doubled =
    // around { ... }` is a value of that type, not a function of a Step. In
    // a module, the arrow was read as the binding's own parameter
    // (kexhq/kex#763).
    // Unless another definition takes what the annotation says:
    // `printLine : Showable -> Void` is `printLine(msg)`'s, beside a bare
    // `foul printLine = ...`.
    const auto definedWithArity = [&](std::size_t arity) {
        for (const auto& key :
             {def.name, m_currentModulePath.empty()
                            ? def.name
                            : kex::mangle::qualify(m_currentModulePath, def.name)}) {
            if (const auto found = m_userSignatures.find(key); found != m_userSignatures.end()) {
                for (const auto& signature : found->second) {
                    if (signature.clause && signature.params.size() == arity) {
                        return true;
                    }
                }
            }
        }
        return false;
    };
    std::optional<Signature> valueContract;
    if (declared && !declared->params.empty() && !def.clauses.empty() &&
        !def.clauses.front().hasParamList && def.clauses.front().params.empty() &&
        !definedWithArity(declared->params.size())) {
        valueContract = *declared;
        valueContract->result = Type::func(valueContract->params, valueContract->result);
        valueContract->params.clear();
        valueContract->requiredParams.reset();
        declared = &*valueContract;
    }
    // `(Integer, Integer) -> Integer` is a function of one tuple. Over a
    // definition of two parameters it almost certainly meant two, and applied
    // anyway it typed `a` as the tuple and invented a `B`, so the body and
    // every right call were errors (kexhq/kex#785). Said once, and not
    // applied: the definition is checked, and called, as written.
    if (declared && declared->params.size() == 1 && !def.clauses.empty()) {
        const auto arity = def.clauses.front().params.size();
        const auto* tuple = std::get_if<TupleType>(&resolve(declared->params.front())->kind);
        if (tuple && arity > 1 && tuple->elements.size() == arity) {
            std::string curried;
            for (const auto& element : tuple->elements) {
                curried += typeToString(element) + " -> ";
            }
            curried += typeToString(declared->result);
            error(
                diag::Code::AnnotationTupleForParameters, def.location,
                {{"name", def.name},
                 {"tuple", typeToString(declared->params.front())},
                 {"count", std::to_string(arity)},
                 {"curried", curried}});
            const auto wrong = *declared;
            declared = nullptr;
            const auto isWrong = [&](const Signature& signature) {
                return !signature.clause && signature.params.size() == 1 &&
                       typesEqual(signature.params.front(), wrong.params.front());
            };
            for (const auto& key :
                 {def.name, m_currentModulePath.empty()
                                ? def.name
                                : kex::mangle::qualify(m_currentModulePath, def.name)}) {
                if (const auto found = m_userSignatures.find(key);
                    found != m_userSignatures.end()) {
                    std::erase_if(found->second, isWrong);
                }
            }
            m_scopedDeclaredSignatures.erase(declarationKey);
            scopedDeclared = m_scopedDeclaredSignatures.end();
            m_annotationDeclared.erase(def.name);
        }
    }

    // A `:>` declaration inside `make` is the function's contract just as a
    // standalone annotation is for a top-level function. The registered
    // receiver signature includes `this`; FunctionDef clauses do not, so use
    // a receiver-less copy while checking their parameters and return bodies.
    // Without this, clause-style implementations were inferred from scratch:
    // a generic callback parameter could collapse to Void and poison calls in
    // a later function even though the declared interface returned `[X]`.
    // A contract belongs to the type whose `make` declares it. `argMatchesParam`
    // alone is not enough: any value passes as an Optional, so `Rational`'s `to`
    // would take Optional's `to :> Type<T> -> T?` as its own.
    const auto sameNamedType = [&](const TypePtr& receiver) {
        const auto mine = resolve(m_currentMakeType);
        const auto theirs = resolve(receiver);
        const auto* mineNamed = std::get_if<NamedType>(&mine->kind);
        const auto* theirsNamed = std::get_if<NamedType>(&theirs->kind);
        if (mine->kind.index() != theirs->kind.index()) {
            return false;
        }
        return !mineNamed || mineNamed->name == theirsNamed->name;
    };
    const auto isOwnReceiver = [&](const TypePtr& receiver) {
        return argMatchesParam(m_currentMakeType, receiver) && sameNamedType(receiver);
    };
    std::optional<Signature> makeDeclared;
    if (!declared && m_inMakeBlock && m_currentMakeType && m_annotatedFunctions.count(def.name)) {
        if (auto functions = m_receiverSignatures.find(def.name);
            functions != m_receiverSignatures.end()) {
            const auto arity = def.clauses.empty() ? size_t(0) : def.clauses.front().params.size();
            const auto receiverOffset = receiverIsFirstParam ? 0u : 1u;
            for (const auto& signature : functions->second) {
                if (signature.makeModule != m_currentMakeModule ||
                    signature.params.size() != arity + receiverOffset ||
                    !isOwnReceiver(signature.params.front())) {
                    continue;
                }
                if (makeDeclared) {
                    makeDeclared.reset();
                    break;
                }
                makeDeclared = signature;
                if (!receiverIsFirstParam) {
                    makeDeclared->params.erase(makeDeclared->params.begin());
                }
            }
        }
        // A definition no declaration of this type has the arity of is an
        // overload of its own, when the declared one is defined as well.
        // Otherwise it is the declared function written wrongly: held to that
        // declaration, as a free function is, so `let ship(Paid(_), id)` under
        // `ship :> String -> Reply` matches a String (kexhq/kex#1362).
        const auto written =
            def.clauses.empty() ? size_t(0) : ast::makeFunctionArity(def.clauses.front()) - 1;
        const bool isValue = !def.clauses.empty() && !def.clauses.front().hasParamList &&
                             def.clauses.front().params.empty();
        if (!def.isSlot && def.hook == ast::ServingHook::None && !isValue && !def.clauses.empty() &&
            !isStandardLibrarySource(def.location.file) &&
            !hasAnnotatedSignatureForReceiver(
                def.name, m_currentMakeType, written, m_currentMakeModule)) {
            const auto defined = m_definedReceiverKeys.find(def.name);
            const Signature* unmet = nullptr;
            bool several = false;
            if (auto functions = m_receiverSignatures.find(def.name);
                functions != m_receiverSignatures.end()) {
                for (const auto& signature : functions->second) {
                    if (signature.params.empty() || signature.clause ||
                        signature.makeModule != m_currentMakeModule ||
                        !isOwnReceiver(signature.params.front())) {
                        continue;
                    }
                    const auto takes = signature.params.size() - 1;
                    if (!hasAnnotatedSignatureForReceiver(
                            def.name, m_currentMakeType, takes, m_currentMakeModule) ||
                        (defined != m_definedReceiverKeys.end() &&
                         defined->second.contains(
                             {m_currentMakeModule,
                              annotatedReceiverKey(m_currentMakeType, takes)})) ||
                        std::ranges::any_of(functions->second, [&](const Signature& other) {
                            return other.clause && other.makeModule == m_currentMakeModule &&
                                   other.params.size() == signature.params.size() &&
                                   isOwnReceiver(other.params.front());
                        })) {
                        continue;
                    }
                    several = unmet != nullptr;
                    unmet = &signature;
                }
            }
            if (unmet && !several) {
                error(diag::Code::MakeSignatureUndefined, def.location, {{"name", def.name}});
                makeDeclared = *unmet;
                if (!receiverIsFirstParam) {
                    makeDeclared->params.erase(makeDeclared->params.begin());
                }
            }
        }
        if (makeDeclared) {
            declared = &*makeDeclared;
        }
    }
    const bool hasDeclaredContracts =
        scopedDeclared != m_scopedDeclaredSignatures.end() || makeDeclared.has_value();

    // Resolve inline return type annotation (-> Type on the function def line),
    // present when no separate TypeAnnotation declaration exists.
    TypePtr inlineReturnType;
    if (!def.clauses.empty() && def.clauses[0].returnAnnotation) {
        auto gvars = m_currentMakeTargetVars;
        inlineReturnType = resolveTypeExpr(**def.clauses[0].returnAnnotation, gvars);
        if (declared && !containsOpenType(declared->result) &&
            !containsOpenType(inlineReturnType) &&
            !typesEqual(resolve(declared->result), resolve(inlineReturnType))) {
            error(
                diag::Code::InlineReturnTypeDisagrees, (*def.clauses[0].returnAnnotation)->location,
                {{"name", def.name},
                 {"inline", typeToString(resolve(inlineReturnType))},
                 {"declared", typeToString(resolve(declared->result))}});
        }
    }

    // A member that declares no result answers to the result a trait its
    // type claims requires of it: `foul getChar = "c"` implementing IO's
    // `getChar :> String?` was accepted, and failed at its caller's first
    // `.or` (found by `make fuzz-metamorphic`). A result bounded by a trait
    // binds too: `area :> Float` takes any Float, never a String
    // (kexhq/kex#642).
    // Its parameters, where they are annotated, must take what the
    // requirement passes them.
    // Of same-arity overloads (`take(text: String)` beside `take(count:
    // Integer)`), the one this clause's annotations take answers it: held to
    // the first, the Integer overload was "required to take String"
    // (kexhq/kex#623).
    const Signature* requirement = nullptr;
    std::deque<Signature> ownedRequirements;
    // A clause written with its receiver as a pattern (`let kind(@Kilo(unit))`)
    // answers a requirement with the parameters after it.
    std::size_t requirementOffset = 0;
    if (!declared && m_inMakeBlock && m_currentMakeType && !def.clauses.empty()) {
        const auto& params = def.clauses.front().params;
        requirementOffset =
            !params.empty() && params.front().pattern && *params.front().pattern &&
                    std::holds_alternative<ast::ThisPattern>((*params.front().pattern)->kind)
                ? 1
                : 0;
        auto genericVars = m_currentMakeTargetVars;
        auto answers = [&](const Signature& required) {
            for (size_t pi = requirementOffset; pi < params.size(); ++pi) {
                if (params[pi].type &&
                    !argMatchesParam(
                        resolve(
                            bindThis(required.params[pi - requirementOffset], m_currentMakeType)),
                        resolveTypeExpr(**params[pi].type, genericVars))) {
                    return false;
                }
            }
            return true;
        };
        for (const auto* required : m_traits.requiredOverloads(m_currentMakeType, def.name)) {
            // A requirement over a constructor (`into : F<A> -> (A -> F<B>) ->
            // F<B>`) writes its receiver: at this type, and without it, it
            // types the parameters an implementation writes (`let into(f)`).
            if (const auto applied = constructorRequirementAt(*required, m_currentMakeType)) {
                ownedRequirements.push_back(*applied);
                required = &ownedRequirements.back();
            }
            if (required->params.size() + requirementOffset == params.size() &&
                (!requirement || (!answers(*requirement) && answers(*required)))) {
                requirement = required;
            }
        }
        // An overload beside the one implementing the requirement is the type's
        // own: Complex's `+(other: Number)`, in another `make` block than the
        // `+(other: Complex)` that Numeric requires, is held to nothing
        // (kexhq/kex#894).
        if (requirement && !answers(*requirement)) {
            const auto implemented = [&](const Signature& signature) {
                if (signature.params.size() != requirement->params.size() + 1 ||
                    !typesEqual(resolve(signature.params.front()), resolve(m_currentMakeType))) {
                    return false;
                }
                for (std::size_t i = 0; i < requirement->params.size(); ++i) {
                    if (!argMatchesParam(
                            resolve(bindThis(requirement->params[i], m_currentMakeType)),
                            resolve(signature.params[i + 1]))) {
                        return false;
                    }
                }
                return true;
            };
            if (const auto own = m_receiverSignatures.find(def.name);
                own != m_receiverSignatures.end() &&
                std::any_of(own->second.begin(), own->second.end(), implemented)) {
                requirement = nullptr;
            }
        }
    }
    TypePtr requiredResult;
    // A result the implementation writes is still the requirement's: `let area
    // -> String` where the trait requires `area :> Float` was accepted, the
    // annotation overriding the requirement, and a caller holding a `Shape`
    // got a String (the plan's §11, item 2; #642).
    if (requirement && requirement->result && inlineReturnType) {
        const auto wanted = resolve(bindThis(requirement->result, m_currentMakeType));
        const auto written = resolve(inlineReturnType);
        if (wanted && isConcreteOrBound(wanted) && !typesEqual(wanted, Type::voidType()) &&
            !isUndetermined(written) && !argMatchesParam(written, wanted)) {
            error(
                diag::Code::RequiredDeclaredReturn, (*def.clauses[0].returnAnnotation)->location,
                {{"name", def.name},
                 {"expected", typeToString(wanted)},
                 {"actual", typeToString(written)}});
        }
    }
    if (requirement && !inlineReturnType) {
        // Letters included: `bind(address, block)` implementing `bind : String ->
        // (TCPListener -> A) -> Result<A, NetError>` answers the `A` its block
        // does, the parameters having taken the requirement's letters too.
        if (auto result = bindThis(requirement->result, m_currentMakeType);
            result && !typesEqual(resolve(result), Type::voidType()) &&
            !std::holds_alternative<UnknownType>(resolve(result)->kind) &&
            (isConcreteOrBound(resolve(result)) || containsTypeVariable(resolve(result)))) {
            requiredResult = std::move(result);
        }
    }

    auto returnType = declared           ? declared->result
                      : inlineReturnType ? inlineReturnType
                                         : freshTypeVar();
    // The function name is deliberately NOT bound as a variable here. It used
    // to be defined as its own RETURN type, which made a function that
    // returns a function indistinguishable from that returned function: the
    // call-resolution path below looks a name up as a local FuncType binding
    // before consulting registered signatures, so `foul mk() -> (String ->
    // String)` resolved `mk()` against the CLOSURE's arity and reported
    // "`mk` expects 1 argument(s), got 0" (kexhq/kex#288). Calls resolve
    // through m_functionSignatures, so nothing needs the binding.

    // A concrete annotation on one clause is the public parameter contract
    // for sibling pattern clauses too (`factorial(0)` beside
    // `factorial(n: Int)`). A literal by itself is only a match condition,
    // however: numeric patterns deliberately match across the Integer/Float
    // tower, so `classify(0)` beside an unannotated catch-all must not narrow
    // the whole function to Integer.
    std::vector<TypePtr> siblingParamContracts;
    const auto namesItsOwnType = [](const ast::Param& param) {
        if (!param.pattern || !*param.pattern) {
            return false;
        }
        const auto& kind = (*param.pattern)->kind;
        if (const auto* record = std::get_if<ast::RecordPattern>(&kind)) {
            return !record->typeName.empty();
        }
        return std::holds_alternative<ast::TypePattern>(kind);
    };
    for (const auto& clause : def.clauses) {
        if (siblingParamContracts.size() < clause.params.size()) {
            siblingParamContracts.resize(clause.params.size());
        }
        auto clauseGenerics = m_currentMakeTargetVars;
        for (size_t pi = 0; pi < clause.params.size(); ++pi) {
            if (!siblingParamContracts[pi] && clause.params[pi].type) {
                siblingParamContracts[pi] =
                    resolveTypeExpr(**clause.params[pi].type, clauseGenerics);
            }
        }
    }
    if (auto provisional = m_userSignatures.find(def.name); provisional != m_userSignatures.end()) {
        for (const auto& signature : provisional->second) {
            if (signature.params.size() != siblingParamContracts.size()) {
                continue;
            }
            for (size_t pi = 0; pi < signature.params.size(); ++pi) {
                if (!siblingParamContracts[pi] &&
                    std::any_of(
                        def.clauses.begin(), def.clauses.end(),
                        [&](const auto& clause) {
                            return pi < clause.params.size() && clause.params[pi].pattern &&
                                   std::holds_alternative<ast::LiteralPattern>(
                                       (*clause.params[pi].pattern)->kind);
                        }) &&
                    !std::holds_alternative<TypeVar>(signature.params[pi]->kind) &&
                    !std::holds_alternative<UnknownType>(signature.params[pi]->kind)) {
                    siblingParamContracts[pi] = signature.params[pi];
                }
            }
        }
    }

    // An overload set folded into one definition, a contract written above
    // each clause (`speak : Cat -> String` over `let speak(c)`, then
    // `speak : Dog -> String` over `let speak(d)`): clause i implements the
    // i-th, both in source order. Several contracts over ONE clause are one
    // permissive body's (`FS.File.open` by mode), so the counts must agree.
    std::vector<const Signature*> clauseContracts;
    if (!declared && !m_inMakeBlock && def.clauses.size() > 1 &&
        scopedDeclared != m_scopedDeclaredSignatures.end()) {
        const auto arity = def.clauses.front().params.size();
        for (const auto& signature : scopedDeclared->second) {
            if (signature.params.size() == arity) {
                clauseContracts.push_back(&signature);
            }
        }
        const bool oneArity =
            std::all_of(def.clauses.begin(), def.clauses.end(), [&](const auto& clause) {
                return clause.params.size() == arity;
            });
        if (!oneArity || clauseContracts.size() != def.clauses.size()) {
            clauseContracts.clear();
        }
    }

    // One body is one overload; in a `make` block it may have rivals.
    const auto written = def.clauses.size() > 1 || m_inMakeBlock
                             ? declaredParameterTypes(def, clauseContracts)
                             : std::vector<std::vector<TypePtr>>{};
    decideOverloads(def, written);
    if (m_inMakeBlock) {
        m_makeFunctionTypes.emplace_back(&def, written);
    }
    checkClauseDefaults(def, written);

    std::vector<Signature> signatures;
    for (size_t ci = 0; ci < def.clauses.size(); ci++) {
        const auto& clause = def.clauses[ci];
        const Signature* contract = declared                      ? declared
                                    : ci < clauseContracts.size() ? clauseContracts[ci]
                                                                  : nullptr;
        // Every inference variable from here on belongs to THIS clause, and
        // is the clause's to quantify over once its body is checked. Anything
        // older is an enclosing inference's — see generalizeSignature.
        const int typeVarMark = m_nextTypeVar;
        // Published for checkCall, which needs the same "created by this
        // clause" test to decide whether calling a variable-typed binding may
        // constrain that variable to a function type. Restored on every exit
        // from the clause, including the nested definitions inside it.
        struct ClauseVarMark {
            int& slot;
            int previous;
            ~ClauseVarMark() {
                slot = previous;
            }
        } clauseVarMark{m_clauseVarMark, m_clauseVarMark};
        struct RestoreOpenParameters {
            bool& slot;
            bool saved;
            ~RestoreOpenParameters() {
                slot = saved;
            }
        } openParameters{m_openParameters, std::exchange(m_openParameters, false)};
        m_clauseVarMark = typeVarMark;
        pushScope();
        if (m_inMakeBlock && m_currentMakeType) {
            auto receiver = resolve(m_currentMakeType);
            if (auto* named = std::get_if<NamedType>(&receiver->kind);
                named && (findRecordFields(*named) != m_recordFields.end())) {
                defineVar("new", m_currentMakeType, {.isVar = true, .implicit = true});
            }
        }
        // A slot's implicit names besides `this` and `new`: `self`, the server's
        // own handle, and in a slot that may answer later (`-> Reply<T>`),
        // `sender`, the sender waiting for the answer.
        const auto slotResult = resolve(returnType);
        const auto* slotReply =
            def.isSlot && !def.isAsync ? std::get_if<NamedType>(&slotResult->kind) : nullptr;
        const bool replySlot = slotReply && slotReply->name == kex::names::kReplyType &&
                               slotReply->typeArgs.size() == 1;
        const bool servingHandler = def.isSlot || def.hook != ast::ServingHook::None;
        if (servingHandler && m_currentMakeType) {
            defineVar(
                "self", Type::named(kex::names::kServerType, {m_currentMakeType}),
                {.isVar = false, .implicit = true});
        }
        if (replySlot) {
            defineVar(
                "sender", Type::named("Sender", {slotReply->typeArgs.front()}),
                {.isVar = false, .implicit = true});
        }
        const bool previousCastSlot = m_inCastSlot;
        m_inCastSlot = def.isSlot && def.isAsync;
        const auto previousSlot = m_currentSlot;
        const bool previousSlotReplies = m_currentSlotReplies;
        m_currentSlot = servingHandler ? def.name : std::string{};
        m_currentSlotReplies = replySlot;
        auto genericVars = m_currentMakeTargetVars;
        std::vector<TypePtr> paramTypes;
        for (size_t pi = 0; pi < clause.params.size(); pi++) {
            const auto& param = clause.params[pi];
            // A bare type name takes that type as a value, whatever says what
            // the parameter's type is (`to : A -> Type<T> -> T?` for
            // `let to(value, String)`).
            if (auto selector = typeSelectorParameter(param)) {
                m_typeSelectorPatterns[param.pattern->get()] = std::move(selector);
            }
            // Use declared param type if available and the annotation covers
            // this position; fall back to inline annotation or fresh TypeVar.
            TypePtr paramType;
            if (contract && pi < contract->params.size() && !param.type) {
                paramType = contract->params[pi];
            } else if (
                requirement && pi >= requirementOffset &&
                pi - requirementOffset < requirement->params.size() && !param.type &&
                !param.pattern && param.name) {
                // A trait's requirement types what its implementation leaves
                // unwritten: `foul read(path)` implementing FS.File's
                // `read : FilePath -> ...` takes a FilePath, as the guide says
                // ("the trait already types them").
                paramType = resolve(
                    bindThis(requirement->params[pi - requirementOffset], m_currentMakeType));
            } else if (auto literal = literalParameterType(clause, param)) {
                paramType = std::move(literal);
            } else if (
                !param.type && !param.signatureType && !namesItsOwnType(param) &&
                pi < siblingParamContracts.size() && siblingParamContracts[pi]) {
                // A parameter that already says what it takes belongs to that
                // clause, not to a sibling clause's annotation: `Query.from`
                // takes a list in one declaration and a Map in the next, and
                // `respond(JSON { status, body }, route)` a JSON beside a
                // `respond(reply: String, route)`.
                paramType = siblingParamContracts[pi];
            } else if (const auto patternAdt = !param.type && pi > 0 && param.pattern
                                                   ? receiverPatternAdt(**param.pattern)
                                                   : std::string{};
                       !patternAdt.empty()) {
                // `@TimeUnit.Hour` after the receiver (`let *(@Watt,
                // @TimeUnit.Hour)`): a value of the type its constructor
                // builds, TimeUnit here.
                paramType = Type::named(patternAdt);
            } else if (
                !param.type && param.pattern && !(pi == 0 && receiverIsFirstParam) &&
                !constructorPatternType(**param.pattern).empty()) {
                // A parameter matched by a constructor (`area(Circle(r))`) is of
                // the type the constructor builds. Left a fresh variable, the
                // clauses generalized to `A -> Float`, and `xs.map(area)` was
                // typed from nothing (kexhq/kex#753).
                paramType = Type::named(constructorPatternType(**param.pattern));
            } else if (
                !param.type && pi == 0 && receiverIsFirstParam && m_currentMakeType &&
                param.pattern &&
                (std::holds_alternative<ast::RecordPattern>((*param.pattern)->kind) ||
                 std::holds_alternative<ast::ThisPattern>((*param.pattern)->kind))) {
                // A receiver destructured in place (`let distance({ x: x1,
                // y: y1 }, other)`), or matched as the explicit receiver
                // (`let factor(@Px)` in `make CssUnit`), IS the make target,
                // so its fields bind
                // with their declared types. A fresh variable left them to
                // arithmetic, which generalized `x1 * x1` to a bare `N` that
                // `Float.sqrt` then rejected.
                paramType = m_currentMakeType;
            } else if (param.type) {
                paramType = resolveTypeExpr(**param.type, genericVars);
                // A separate annotation is what callers are checked against:
                // the definition must take what it lets them pass. `double :
                // Integer -> Integer` over `let double(n: String)` was called
                // with 4 (kexhq/kex#791).
                if (declared && def.clauses.size() == 1 && pi < declared->params.size() &&
                    declared->params.size() == clause.params.size() &&
                    scopedDeclared != m_scopedDeclaredSignatures.end() &&
                    scopedDeclared->second.size() == 1) {
                    const auto said = resolve(declared->params[pi]);
                    const auto written = resolve(paramType);
                    if (isConcreteValue(said) && !containsTypeVariable(said) &&
                        isConcreteValue(written) && !containsTypeVariable(written) &&
                        !argMatchesParam(said, written)) {
                        error(
                            diag::Code::AnnotationParamDisagrees, (*param.type)->location,
                            {{"name", def.name},
                             {"param", param.name.value_or("_")},
                             {"declared", typeToString(said)},
                             {"written", typeToString(written)}});
                    }
                }
                if (requirement && pi >= requirementOffset &&
                    pi - requirementOffset < requirement->params.size()) {
                    if (const auto passed = resolve(bindThis(
                            requirement->params[pi - requirementOffset], m_currentMakeType));
                        passed && isConcreteOrBound(passed) &&
                        !isUndetermined(resolve(paramType)) &&
                        !argMatchesParam(passed, paramType)) {
                        error(
                            diag::Code::RequiredParamType, (*param.type)->location,
                            {{"name", def.name},
                             {"expected", typeToString(passed)},
                             {"param", param.name.value_or("_")},
                             {"actual", typeToString(paramType)}});
                    }
                }
            } else if (auto selector = typeSelectorParameter(param)) {
                paramType = std::move(selector);
            } else {
                paramType = freshTypeVar();
                m_openParameters = true;
                if (auto* var = std::get_if<TypeVar>(&paramType->kind)) {
                    m_unannotatedParamVars.insert(var->id);
                    // A free function of one clause: what its body calls on this
                    // parameter is asked of every argument passed for it. Several
                    // clauses may each take another shape, and a `make`
                    // function's parameters sit beside an implicit receiver.
                    if (!m_inMakeBlock && def.clauses.size() == 1 && !def.name.empty()) {
                        m_unannotatedParamOwner[var->id] = {
                            def.name + "/" + std::to_string(clause.params.size()), pi};
                    }
                }
            }
            paramTypes.push_back(paramType);
            if (param.name.has_value() && *param.name != "_") {
                // Only a written type: an unannotated parameter takes what
                // each call passes (`twice(2)`, `twice(2.5)`).
                if (param.type || param.signatureType) {
                    m_parameterTypes[&param] = paramType;
                }
                defineVar(
                    *param.name, paramType,
                    {false, false, param.location.line, param.location.column});
                if (m_recordsNames && param.location.line > 0) {
                    m_bindingSites.emplace_back(*param.name, param.location);
                    m_patternBindings.push_back({*param.name, param.location, paramType});
                }
            }
            if (param.pattern) {
                bindPatternVars(**param.pattern, paramType);
            }
            if ((param.type || param.signatureType) && !declaredTraitOf(paramType).empty()) {
                m_traitTypedParameters.insert(&param);
            }
            // A parameter declared as a trait is passed with its dictionary.
            if (param.type && *param.type &&
                std::holds_alternative<ast::TypeName>((*param.type)->kind)) {
                if (auto trait = declaredTraitOf(paramType); !trait.empty()) {
                    m_parameterTraits[&param] = std::move(trait);
                }
            }
            if (param.defaultValue && *param.defaultValue) {
                auto actual = resolve(inferExpr(**param.defaultValue));
                if (!std::holds_alternative<UnknownType>(actual->kind) &&
                    !std::holds_alternative<TypeVar>(actual->kind) &&
                    !argMatchesParam(actual, paramType) &&
                    !literalCoercesTo(**param.defaultValue, paramType)) {
                    typeMismatch((*param.defaultValue)->location, paramType, actual);
                }
                settleLiterals(**param.defaultValue, paramType);
            }
        }
        if (declared && declared->params.size() != clause.params.size()) {
            bool hasMatchingAnnotation = false;
            auto it = m_annotationArities.find(declarationKey);
            if (it != m_annotationArities.end()) {
                hasMatchingAnnotation = it->second.count(clause.params.size()) > 0;
            }
            // A clause of the declared arity elsewhere makes this one an
            // overload the declaration does not describe (`printLine` beside
            // `printLine(msg)`), not a declaration that disagrees with it.
            if (!hasMatchingAnnotation && !definedWithArity(declared->params.size()) &&
                m_diagnostics) {
                warning(
                    diag::Code::AnnotationArityMismatch, def.location,
                    {{"name", def.name},
                     {"declared", std::to_string(declared->params.size())},
                     {"actual", std::to_string(clause.params.size())}});
            }
        }
        // The `.try`s of this clause's own body (not a block's, not a
        // `trying`'s), for the check against its declared result below.
        std::vector<std::pair<SourceLocation, TypePtr>> clauseTries;
        std::vector<std::pair<const ast::Expr*, TypePtr>> clauseReturns;
        auto* const outerTries = std::exchange(m_clauseTries, &clauseTries);
        auto* const outerReturns = std::exchange(m_clauseReturns, &clauseReturns);
        const auto outerTriesDepth = std::exchange(m_clauseTriesDepth, m_blockDepth);
        // An inline result annotation shares the clause's type parameters:
        // `let wrap(value: A) -> A? = None` relates its result to `value`.
        // The early resolution above uses a separate map for declaration
        // validation; publishing it would turn the result's A into another
        // generic and accept `let n: Integer? = wrap("text")`.
        auto effectiveReturnType = contract ? contract->result
                                   : clause.returnAnnotation
                                       ? resolveTypeExpr(**clause.returnAnnotation, genericVars)
                                   : inlineReturnType ? inlineReturnType
                                                      : requiredResult;
        // The variables this clause's own annotations write stand for every
        // type while its body is checked.
        const auto outerRigid = m_rigidVars;
        if (!contract) {
            for (const auto& [written, variable] : genericVars) {
                if (const auto id = typeVariableId(variable);
                    id && isInferenceVariable(typeVarFromId(*id)) &&
                    !m_currentMakeTargetVars.contains(written)) {
                    m_rigidVars.emplace(*id, written);
                }
            }
        }
        // The declared result is what a `match` or `if` ending the body must
        // produce, as a `let` annotation is for its value: each arm fits it,
        // not the first arm's type. Not a result with a letter any type fills,
        // which every arm would fit; one of this clause's own letters fits only
        // itself (`-> A?` for `then x else None`).
        const bool expectsResult =
            effectiveReturnType && !anyType(effectiveReturnType, [&](const TypePtr& part) {
                const auto id = typeVariableId(resolve(part));
                return id && !m_rigidVars.contains(*id);
            });
        // `A.identity` in the body goes through the clause's own A.
        // So does one its signature line bounds (`total : M is Monad => ...`),
        // which is the placeholder the contract's types hold.
        if (contract && clause.signature) {
            for (const auto& [letter, _] : clause.signature->typeParamBounds) {
                const auto boundHere = [&](const TypePtr& type) {
                    const auto* bound = std::get_if<ConstrainedType>(&type->kind);
                    return bound && bound->varName == letter;
                };
                const auto adopt = [&](const TypePtr& part) {
                    const auto* both = std::get_if<IntersectionType>(&part->kind);
                    if (!boundHere(part) &&
                        !(both &&
                          std::any_of(both->members.begin(), both->members.end(), boundHere))) {
                        return false;
                    }
                    genericVars.try_emplace(letter, part);
                    return true;
                };
                if (std::none_of(
                        contract->params.begin(), contract->params.end(),
                        [&](const TypePtr& param) { return anyType(param, adopt); }) &&
                    contract->result) {
                    anyType(contract->result, adopt);
                }
            }
        }
        const auto outerBodyTypeVars = std::exchange(m_bodyTypeVars, genericVars);
        // Variables made from here on are the body's own; the parameters'
        // came before, and stay in a joined result (kexhq/kex#1237).
        const int bodyVarMark = m_nextTypeVar;
        const auto bound = bodyBindings();
        auto bodyType = inferBody(clause.body, expectsResult ? effectiveReturnType : nullptr);
        m_bodyTypeVars = outerBodyTypeVars;
        // With no declared result, an early `return` answers the call as the
        // last value does: `return false` beside `return Error(…)` made the
        // function a Result, and `filter(~isPrime?)` passed it as a Bool.
        if (!effectiveReturnType) {
            bodyType = joinedReturns(bodyType, clause.body, clauseReturns, bodyVarMark);
        }
        // A body ending in one of them gives that variable, not the declared
        // result: `-> Integer = a` for `a: A`, `-> A = b` for `b: B`.
        if (const auto produced = typeVariableId(resolve(bodyType));
            produced && m_rigidVars.contains(*produced) && effectiveReturnType) {
            const auto declared = resolve(effectiveReturnType);
            const auto declaredVar = typeVariableId(declared);
            if ((isConcreteValue(declared) && !containsTypeVariable(declared)) ||
                (declaredVar && *declaredVar != *produced && m_rigidVars.contains(*declaredVar))) {
                error(
                    diag::Code::ReturnsRigidTypeVariable, def.location,
                    {{"name", def.name},
                     {"expected", typeToString(effectiveReturnType)},
                     {"variable", m_rigidVars.at(*produced)}});
            }
        }
        // A clause's `rescue` answers the call as its body would have: each
        // arm's value is the result, and `rescue return x` is one of its
        // `return`s, so both are held to the declared result (kexhq/kex#876).
        if (clause.rescue) {
            checkRescue(
                *clause.rescue, &bound,
                [&](const TypePtr& arm, const ast::Expr& value) {
                    if (!effectiveReturnType || containsOpenType(effectiveReturnType)) {
                        return;
                    }
                    const auto actual = resolve(arm);
                    if (isUndetermined(actual) || std::holds_alternative<NeverType>(actual->kind) ||
                        containsOpenType(actual) || argMatchesParam(actual, effectiveReturnType) ||
                        literalCoercesTo(value, effectiveReturnType)) {
                        return;
                    }
                    error(
                        diag::Code::ReturnsOtherTypeHere, value.location,
                        {{"name", def.name},
                         {"expected", typeToString(effectiveReturnType)},
                         {"actual", typeToString(actual)}});
                },
                &clauseTries);
        }
        // Kept for the check of the body against the declared result below.
        const auto clauseRigid = m_rigidVars;
        m_rigidVars = outerRigid;
        m_clauseTries = outerTries;
        m_clauseReturns = outerReturns;
        m_clauseTriesDepth = outerTriesDepth;
        m_inCastSlot = previousCastSlot;
        m_currentSlot = previousSlot;
        m_currentSlotReplies = previousSlotReplies;
        // Verify body matches declared return type (if declared and concrete).
        // Use argMatchesParam (not typesEqual) to apply the same trait-family
        // relaxations that call-site checking uses — e.g. Int and Integer are
        // compatible, so `add : Int -> Int -> Int` with a body returning
        // Integer (inferred from literal arithmetic) isn't a mismatch.
        // Unless the clause rescues what its `.try`s fail with.
        if (effectiveReturnType && !clause.rescue && !clause.isCompileTime) {
            refuseUnheldTries(def.name, effectiveReturnType, clauseTries);
        }
        // A `return` leaves with its value as the result, so the value must be
        // what the clause declares, as the body's last value must (below).
        // An atom outside the declared set of atoms, as the last value or a
        // `return`'s (kexhq/kex#641).
        if (effectiveReturnType && !clause.body.empty()) {
            std::vector<const ast::Expr*> results{clause.body.back().get()};
            for (const auto& [returned, _] : clauseReturns) {
                if (returned != results.front()) {
                    results.push_back(returned);
                }
            }
            for (const auto* result : results) {
                if (const auto* returned =
                        result ? std::get_if<ast::ReturnExpr>(&result->kind) : nullptr) {
                    result = returned->value.get();
                }
                if (const auto* guarded =
                        result ? std::get_if<ast::TrailingIf>(&result->kind) : nullptr) {
                    result = guarded->expr.get();
                }
                // `let plane(image) -> Binary = BEAM.wxImage.getAlpha(image)`.
                adoptForeignResult(result, effectiveReturnType);
                if (result && literalOutsideSet(*result, effectiveReturnType)) {
                    typeMismatch(
                        result->location, effectiveReturnType,
                        Type::atom(std::get<ast::AtomLiteral>(result->kind).name));
                }
            }
        }
        // Exits a removed form was reported at: the generic mismatch below would
        // only repeat it.
        std::unordered_set<const ast::Expr*> explainedExits;
        // The forms a slot used to answer with, each pointed to its
        // replacement: a map of `reply:`, `new:`, `state:` or `stop:` as an
        // exit, and the next state returned where `new` is now assigned.
        if (servingHandler && !clause.body.empty()) {
            std::vector<const ast::Expr*> exits{clause.body.back().get()};
            for (const auto& [returned, _] : clauseReturns) {
                if (returned != exits.front()) {
                    exits.push_back(returned);
                }
            }
            for (const auto* exit : exits) {
                const ast::Expr* value = exit;
                if (const auto* returned = std::get_if<ast::ReturnExpr>(&value->kind)) {
                    value = returned->value.get();
                }
                if (const auto* guarded =
                        value ? std::get_if<ast::TrailingIf>(&value->kind) : nullptr) {
                    value = guarded->expr.get();
                }
                const auto* map = value ? std::get_if<ast::MapExpr>(&value->kind) : nullptr;
                if (!map) {
                    continue;
                }
                std::string keys;
                for (const auto& entry : map->entries) {
                    const auto* key =
                        entry.key ? std::get_if<ast::AtomLiteral>(&entry.key->kind) : nullptr;
                    if (key && (key->name == "reply" || key->name == "new" ||
                                key->name == "state" || key->name == "stop")) {
                        keys += (keys.empty() ? "" : ", ") + key->name + ":";
                    }
                }
                if (!keys.empty()) {
                    error(diag::Code::SlotOldAnswer, value->location, {{"keys", keys}});
                    explainedExits.insert(exit);
                }
            }
            // `slot reset -> Void = New { count: 0 }`: the next state as the
            // value of a slot that answers nothing, which used to install it.
            const auto* last = clause.body.back().get();
            const bool answersNothing =
                def.isAsync || def.hook != ast::ServingHook::None
                    ? !effectiveReturnType ||
                          typesEqual(resolve(effectiveReturnType), Type::voidType())
                    : effectiveReturnType &&
                          typesEqual(resolve(effectiveReturnType), Type::voidType());
            if (answersNothing && m_currentMakeType &&
                !std::holds_alternative<ast::AssignExpr>(last->kind)) {
                const auto typed = m_typeMap.find(last);
                if (typed != m_typeMap.end() &&
                    typesEqual(resolve(typed->second), resolve(m_currentMakeType))) {
                    std::string written = "New { ... }";
                    if (const auto* id = std::get_if<ast::Identifier>(&last->kind)) {
                        written = id->name;
                    }
                    error(diag::Code::SlotReturnsState, last->location, {{"value", written}});
                    explainedExits.insert(last);
                }
            }
        }
        // `Float` and `Number` are trait bounds, not concrete types, so a
        // result declared as one counted as open, and no `return` from such a
        // function was checked at all: `return "kex"` from `-> Float` passed.
        const auto* numberBound =
            effectiveReturnType ? std::get_if<ConstrainedType>(&resolve(effectiveReturnType)->kind)
                                : nullptr;
        const bool primitiveNumberResult =
            numberBound && primitiveNumberTrait(numberBound->traitName);
        if (effectiveReturnType &&
            (!containsOpenType(effectiveReturnType) || primitiveNumberResult)) {
            for (const auto& [returned, type] : clauseReturns) {
                // A `return x`, or the `x` of a `rescue return x`.
                const auto* asReturn = std::get_if<ast::ReturnExpr>(&returned->kind);
                const auto* value = asReturn ? asReturn->value.get() : returned;
                if (const auto* guarded =
                        value ? std::get_if<ast::TrailingIf>(&value->kind) : nullptr) {
                    value = guarded->expr.get();
                }
                if (value) {
                    settleLiterals(*value, effectiveReturnType);
                }
                const auto actual = resolve(type);
                // An open type can still be judged when no choice for its open
                // parts could make it the declared one: `return Error("bad")` is a
                // `Result<?, String>` whatever its `?`, and never an `Integer`. It
                // went unchecked, and the `Error` came out at the caller as an
                // Integer (kexhq/kex#768).
                const auto declared = resolve(effectiveReturnType);
                const bool plainDeclared = std::holds_alternative<PrimitiveType>(declared->kind) ||
                                           std::holds_alternative<SizedIntType>(declared->kind) ||
                                           std::holds_alternative<SizedFloatType>(declared->kind) ||
                                           primitiveNumberResult;
                const auto* actualNamed = std::get_if<NamedType>(&actual->kind);
                const bool shapedActual =
                    std::holds_alternative<OptionalType>(actual->kind) ||
                    std::holds_alternative<ListType>(actual->kind) ||
                    std::holds_alternative<TupleType>(actual->kind) ||
                    std::holds_alternative<MapType>(actual->kind) ||
                    std::holds_alternative<FuncType>(actual->kind) ||
                    (actualNamed && actualNamed->name == kex::names::kResultType);
                // A Result is never one of another shape either, whatever its
                // open parts: `return Error(Deferred)` from a `-> Reply<Bool>`
                // slot went unchecked, and BEAM refused the reply the walker
                // took. A trait the declared type names is left to the
                // implementations.
                const auto* declaredNamed = std::get_if<NamedType>(&declared->kind);
                const bool shapedDeclared =
                    std::holds_alternative<OptionalType>(declared->kind) ||
                    std::holds_alternative<ListType>(declared->kind) ||
                    std::holds_alternative<TupleType>(declared->kind) ||
                    std::holds_alternative<MapType>(declared->kind) ||
                    std::holds_alternative<FuncType>(declared->kind) ||
                    (declaredNamed && declaredNamed->name != kex::names::kResultType &&
                     !isTrait(declaredNamed->name));
                const bool resultActual =
                    actualNamed && actualNamed->name == kex::names::kResultType;
                const bool judged = !containsOpenType(actual) || (plainDeclared && shapedActual) ||
                                    (resultActual && shapedDeclared);
                if (returned != clause.body.back().get() && judged &&
                    !explainedExits.contains(returned) &&
                    !argMatchesParam(actual, effectiveReturnType) &&
                    !(value && literalCoercesTo(*value, effectiveReturnType))) {
                    error(
                        diag::Code::ReturnsOtherTypeHere, returned->location,
                        {{"name", def.name},
                         {"expected", typeToString(effectiveReturnType)},
                         {"actual", typeToString(actual)}});
                }
            }
        }
        // So is the result, `let ONE -> Byte = 300`; a `return` there is one of
        // the returns above.
        if (effectiveReturnType && !clause.body.empty() && clause.body.back() &&
            !std::holds_alternative<ast::ReturnExpr>(clause.body.back()->kind)) {
            settleLiterals(*clause.body.back(), effectiveReturnType);
        }
        // The clause's own letters are still one fixed type while its result is
        // checked: `-> [X]` takes no `["s"]` (kexhq/kex#1235). Restored above,
        // they let any element fit a letter inside a list or an optional.
        const auto outsideRigid = std::exchange(m_rigidVars, clauseRigid);
        if (effectiveReturnType && isVoidType(resolve(effectiveReturnType)) &&
            !clause.body.empty() && clause.body.back()) {
            settleVoidResult(*clause.body.back());
        }
        if (effectiveReturnType && !std::holds_alternative<TypeVar>(effectiveReturnType->kind) &&
            !std::holds_alternative<UnknownType>(effectiveReturnType->kind) &&
            !deferIfPending(bodyType, effectiveReturnType, def.location) &&
            !std::holds_alternative<UnknownType>(bodyType->kind) &&
            !std::holds_alternative<TypeVar>(bodyType->kind) &&
            !argMatchesParam(bodyType, effectiveReturnType) &&
            !(!clause.body.empty() && explainedExits.contains(clause.body.back().get())) &&
            // `foul first() -> BookId = 1`: a literal result enters the
            // distinct type it is declared to return.
            ![&] {
                if (clause.body.empty() || !clause.body.back()) {
                    return false;
                }
                const ast::Expr* result = clause.body.back().get();
                if (const auto* returned = std::get_if<ast::ReturnExpr>(&result->kind)) {
                    result = returned->value.get();
                }
                return result && literalCoercesTo(*result, effectiveReturnType);
            }()) {
            const bool required = effectiveReturnType == requiredResult;
            // The result that answers the wrong type, underlined against the
            // return type it breaks, when that result is the one at fault: an
            // early `return` of another type leaves it on the declaration.
            const ast::Expr* result = resultExpressionOf(clause);
            const bool resultAtFault = !required && clause.returnAnnotation && result && [&] {
                const auto typed = m_typeMap.find(result);
                return typed != m_typeMap.end() &&
                       typesEqual(resolve(typed->second), resolve(bodyType));
            }();
            if (resultAtFault && hasNoValue(result)) {
                error(diag::Code::IfWithoutElseHasNoValue, result->location);
                labelLast(
                    "this has no value when the condition is false",
                    (*clause.returnAnnotation)->location, "a value is expected because of this");
            } else {
                error(
                    required ? diag::Code::RequiredReturnTypeMismatch
                             : diag::Code::DeclaredReturnTypeMismatch,
                    resultAtFault ? result->location : def.location,
                    {{"name", def.name},
                     {"expected", typeToString(effectiveReturnType)},
                     {"actual", typeToString(bodyType)}});
                if (resultAtFault) {
                    labelLast(
                        "this has type " + typeToString(bodyType),
                        (*clause.returnAnnotation)->location,
                        "expected because of this return type");
                }
            }
        }
        m_rigidVars = outsideRigid;
        // `let half -> Float = 1`: the declared result is final, and takes an
        // integer literal as a float (decision 2).
        if (effectiveReturnType) {
            if (const ast::Expr* result = resultExpressionOf(clause)) {
                settleLiterals(*result, effectiveReturnType);
            }
        }
        // What the body leaves open is the written return type's, as a `let`
        // annotation's (declaredBindingType): `let wrapped() -> Integer? =
        // pure(7)` makes that call's `M` an Optional.
        if (effectiveReturnType && clause.returnAnnotation &&
            isFullyConcrete(resolve(effectiveReturnType)) && containsTypeVariable(bodyType)) {
            unify(bodyType, effectiveReturnType, /*bindRight=*/false);
        }
        // A result written as a type variable promises any type the caller
        // asks for: a body that answers one concrete type, which the
        // variable never became, breaks it (`let same(a: A) -> A = 1`,
        // kexhq/kex#644). The variable is still free after the body only
        // where nothing in it tied the variable to a type. Written on the
        // function itself: a trait's contract names its implementer's type.
        const auto declaredResult = effectiveReturnType ? resolve(effectiveReturnType) : nullptr;
        if (!contract && clause.returnAnnotation && declaredResult &&
            isUndetermined(declaredResult) && containsTypeVariable(declaredResult)) {
            const auto produced = resolve(bodyType);
            if (isConcreteValue(produced)) {
                error(
                    diag::Code::DeclaredReturnTypeMismatch, def.location,
                    {{"name", def.name},
                     {"expected", typeToString(effectiveReturnType)},
                     {"actual", typeToString(produced)}});
            }
        }
        // A declared `-> Number` tied to the parameter that is a `Number`
        // (decision 4) promises the caller's own number type: a body that
        // answers one concrete type (`scale : Number -> Number` with
        // `x * 2.5`, a Float) would type `scale(3)` as an Integer that is 7.5.
        if (!contract && declaredResult) {
            const auto* tied = std::get_if<ConstrainedType>(&declaredResult->kind);
            const auto produced = resolve(bodyType);
            if (tied && tied->genericId < 0 && isConcreteValue(produced)) {
                error(
                    diag::Code::DeclaredReturnTypeMismatch, def.location,
                    {{"name", def.name},
                     {"expected", typeToString(effectiveReturnType)},
                     {"actual", typeToString(produced)}});
            }
        }
        // Resolve TypeVars — body inference may have constrained unannotated
        // params via unifyVar (e.g. `n * 2` → n : Number).
        for (auto& pt : paramTypes) {
            pt = resolve(pt);
        }
        if (ci == 0) {
            m_clauseParamTypes[&def] = paramTypes;
        }
        popScope();
        // Prefer the declared/annotated return type for annotated functions —
        // using the inferred body type would expose internal TypeVars to call
        // sites, which can be incorrectly constrained by the first call.
        auto concrete = [](const TypePtr& t) { return !std::holds_alternative<TypeVar>(t->kind); };
        // A written letter (`-> A`) over a body whose type is not known is the
        // contract still: Map's `reduce` answers its accumulator's A.
        auto resultType =
            (effectiveReturnType && (concrete(effectiveReturnType) ||
                                     std::holds_alternative<UnknownType>(resolve(bodyType)->kind)))
                ? effectiveReturnType
                : resolve(bodyType);
        if (!effectiveReturnType && !clause.rescue && !clauseTries.empty() &&
            !clause.body.empty()) {
            const auto outer = std::exchange(m_rigidVars, clauseRigid);
            resultType = inferredFailingResult(
                def.name, clause.body, clauseTries, resultType,
                clause.isCompileTime ? BodyKind::Constant : BodyKind::Function);
            m_rigidVars = outer;
        }
        m_clauseTypes[&clause] = {
            paramTypes, effectiveReturnType || !clause.rescue ? resultType : nullptr};
        // Trailing parameters with a default are optional at the call site.
        std::size_t required = clause.params.size();
        while (required > 0 && clause.params[required - 1].defaultValue) {
            required--;
        }
        Signature checkedSignature{
            def.name, std::move(paramTypes), resultType, def.isFoul, required};
        // Kept so a call site can place NAMED arguments into this function's
        // parameter slots. Only a FunctionDef knows the names; a `:>`
        // annotation does not spell them.
        for (const auto& param : clause.params) {
            checkedSignature.paramNames.push_back(param.name ? *param.name : "");
        }
        checkedSignature.clause = &clause;
        checkedSignature.declaredAt = declarationSite(def, clause);
        // The pre-pass's result variable for this clause gets the body's
        // answer, before generalizing renames the clause's own variables.
        if (auto pending = m_pendingResults.find(&clause); pending != m_pendingResults.end()) {
            const int id = pending->second;
            m_pendingResults.erase(pending);
            answerPending(id, resultType);
        }
        // And each implementing type's copy of a trait default, `This` its own.
        for (auto [inherited, end] = m_inheritedPendingResults.equal_range(&clause);
             inherited != end; ++inherited) {
            answerPending(inherited->second.second, bindThis(resultType, inherited->second.first));
        }
        m_inheritedPendingResults.erase(&clause);
        // `let id(x) = x` is polymorphic, and every call site must get its own
        // instance of it rather than all of them sharing one variable.
        generalizeSignature(checkedSignature, typeVarMark, bodyType);
        signatures.push_back(std::move(checkedSignature));
    }

    // Clauses one call can reach must answer one type. Each clause is its own
    // signature, and a call takes the first whose parameters accept it, so
    // `let g(0) = (1, 2)` beside `let g(_) = (1, 2, 3)` typed `g(1)` as a pair:
    // `let (p, q) = g(1)` checked clean and BEAM failed the match. Clauses that
    // take different types (`to(String)` beside `to(Float)`) are overloads and
    // answer what they like; generic letters match anything here, so only a
    // real conflict between two concrete shapes is reported.
    if (!declared && clauseContracts.empty() && signatures.size() > 1) {
        for (std::size_t later = 1; later < signatures.size(); ++later) {
            const auto& clause = def.clauses[later];
            for (std::size_t earlier = 0; earlier < later; ++earlier) {
                const auto& first = signatures[earlier];
                const auto& second = signatures[later];
                if (first.params.size() != second.params.size() || !first.result ||
                    !second.result) {
                    continue;
                }
                std::vector<int> journal;
                auto* const outer = std::exchange(m_substJournal, &journal);
                bool overlap = true;
                for (std::size_t pi = 0; overlap && pi < first.params.size(); ++pi) {
                    overlap = unify(first.params[pi], second.params[pi]);
                }
                const bool disagree = overlap && !unify(first.result, second.result);
                m_substJournal = outer;
                for (const int id : journal) {
                    m_subst.erase(id);
                }
                if (disagree) {
                    error(
                        diag::Code::ClauseResultsDisagree,
                        clause.body.empty() ? def.location : clause.body.back()->location,
                        {{"name", def.name},
                         {"clause", std::to_string(later + 1)},
                         {"earlier", std::to_string(earlier + 1)},
                         {"type", typeToString(resolve(second.result))},
                         {"other", typeToString(resolve(first.result))}});
                    break;
                }
            }
        }
    }

    if (!m_inMakeBlock) {
        for (auto& signature : signatures) {
            signature.declaringModule = m_currentModulePath;
        }
    }
    // Preserve the checked declaration interface before the signatures are
    // moved into the unqualified call-resolution table below.
    m_functionSignatures[&def] = signatures;

    // `:>` signatures are registered before bodies are checked, so defaults
    // are not known yet. Copy the checked required arity back now. UFCS counts
    // an implicit receiver as an argument; an explicit @/range receiver
    // pattern already occupies that slot in the clause.
    if (m_inMakeBlock && m_currentMakeType && m_annotatedFunctions.count(def.name)) {
        auto functions = m_receiverSignatures.find(def.name);
        if (functions != m_receiverSignatures.end()) {
            for (auto& function : functions->second) {
                if (function.makeModule != m_currentMakeModule || function.params.empty() ||
                    !sameNamedType(function.params.front())) {
                    continue;
                }
                for (const auto& checked : signatures) {
                    const auto receiverOffset = receiverIsFirstParam ? 0u : 1u;
                    if (function.params.size() != checked.params.size() + receiverOffset) {
                        continue;
                    }
                    function.requiredParams =
                        checked.requiredParams.value_or(checked.params.size()) + receiverOffset;
                    // The annotation gave the types, the definition gives the
                    // names — a named argument at a call site needs both.
                    function.paramNames = checked.paramNames;
                }
            }
        }
    }

    // make-block functions have an implicit `this` receiver, not a regular
    // param — checkCall's UFCS desugaring (receiver as argument 0) would
    // mis-count their arity, so they're checked (body inference still
    // runs above) but not registered for call-site checking.
    // A make-block function defined with `let` (no `:>` annotation) still has to
    // be visible as a local function: m_receiverSignatures was populated ONLY from
    // `:>` declarations, so `make Vec2 do let to(target) -> String? ... end`
    // registered nothing and every `v.to(String)` call resolved to the prelude's
    // generic `to` instead — on BEAM that lowered to `kex_prelude:to`, ignoring
    // the module's own `to__Vec2`.
    if (m_inMakeBlock && m_currentMakeType &&
        !hasAnnotatedSignatureForReceiver(
            def.name, m_currentMakeType,
            def.clauses.empty() ? 0 : def.clauses[0].params.size() - (receiverIsFirstParam ? 1 : 0),
            m_currentMakeModule)) {
        // A function reaches its receiver implicitly through `this`, or as a
        // first parameter that MATCHES the receiver: `let head(@[x | _])`,
        // `let rangeStart(x.._)`. Only the implicit form needs a receiver
        // prepended — doing it for the pattern form invents a wrong arity and
        // makes `list.head` look like a 1-of-2 argument call. A plain named
        // parameter (`let to(target)`) is an ordinary argument.
        // A constructor pattern in first position is the type-selector idiom
        // (`let to(String) -> String?`), an ARGUMENT naming the conversion
        // target — not a receiver match like `@[x | _]` or `x.._`.
        auto& existing = m_receiverSignatures[def.name];
        for (const auto& signature : signatures) {
            Signature withReceiver = signature;
            withReceiver.makeModule = m_currentMakeModule;
            withReceiver.typeValueOwner = typeValueOwner(m_currentMakeType);
            withReceiver.receiverBounds = m_currentMakeBounds;
            if (!receiverIsFirstParam) {
                withReceiver.params.insert(withReceiver.params.begin(), m_currentMakeType);
            }
            if (!receiverIsFirstParam) {
                withReceiver.requiredParams =
                    withReceiver.requiredParams.value_or(signature.params.size()) + 1;
            }
            generalizeTargetVariables(withReceiver, m_currentMakeType);
            // One clause, one signature: the checked body replaces what the
            // pre-pass registered for it. Kept beside it, the placeholder
            // (`Files -> A -> B`) and the checked `Files -> A -> String?`
            // were two candidates, and `this.canned(path)` an overload left
            // to the value. A trait default's clause is registered once per
            // implementing type too: each of those copies is the checked
            // body with `This` that type.
            const bool traitDefault =
                signature.clause && m_traitDefaultClauses.contains(signature.clause);
            if (traitDefault) {
                for (auto& other : existing) {
                    if (other.clause != signature.clause || other.params.empty()) {
                        continue;
                    }
                    const auto inheritor = resolve(other.params.front());
                    if (isThisPlaceholder(inheritor)) {
                        continue;
                    }
                    // A default written with its requirement keeps what the
                    // declaration made of it for this type.
                    if (const auto trait = m_traitDefaultClauses.find(signature.clause);
                        trait != m_traitDefaultClauses.end() &&
                        m_traitDefaultDeclarations.contains({trait->second, def.name})) {
                        continue;
                    }
                    auto bound = withReceiver;
                    for (auto& param : bound.params) {
                        param = bindThis(param, inheritor);
                    }
                    bound.result = bindThis(bound.result, inheritor);
                    // What the clause writes is its contract, which this copy
                    // read with the type's claim (`-> T?` is `Char?` for
                    // `implement: Enumerable<Char>`): only what it leaves
                    // unwritten comes from the body.
                    const auto& written = *signature.clause;
                    const std::size_t offset = receiverIsFirstParam ? 0 : 1;
                    if (written.returnAnnotation && other.result) {
                        bound.result = other.result;
                    }
                    if (bound.params.size() == other.params.size()) {
                        for (std::size_t i = 0; i < written.params.size(); ++i) {
                            if (written.params[i].type && i + offset < bound.params.size()) {
                                bound.params[i + offset] = other.params[i + offset];
                            }
                        }
                    }
                    bound.makeModule = other.makeModule;
                    bound.receiverBounds = other.receiverBounds;
                    other = std::move(bound);
                }
            }
            // Clauses of one default are one function: rebound, `repeat(0)` and
            // `repeat(n: Integer)` both take `(Word, Integer)`, which kept
            // apart read as an ambiguous overload. The first stays, as the
            // first registration does for a `make` function's own clauses.
            if (traitDefault) {
                for (auto later = existing.begin(); later != existing.end();) {
                    later = std::any_of(
                                existing.begin(), later,
                                [&](const Signature& earlier) {
                                    return sameFunction(earlier, *later) &&
                                           earlier.makeModule == later->makeModule;
                                })
                                ? existing.erase(later)
                                : std::next(later);
                }
            }
            const auto placeholder =
                std::find_if(existing.begin(), existing.end(), [&](const Signature& other) {
                    return other.clause == signature.clause;
                });
            if (signature.clause && !traitDefault && placeholder != existing.end()) {
                *placeholder = std::move(withReceiver);
                continue;
            }
            const bool duplicate =
                std::any_of(existing.begin(), existing.end(), [&](const Signature& other) {
                    return sameFunction(other, withReceiver) &&
                           other.makeModule == withReceiver.makeModule;
                });
            if (!duplicate) {
                existing.push_back(std::move(withReceiver));
            }
        }
    }

    if (!m_inMakeBlock) {
        // What this definition contributes, for the qualified publication
        // below — NOT the accumulated bare-name set, which holds every
        // same-named function of every module checked so far.
        std::vector<Signature> publishable;
        // If a declared signature already exists, update its result type with
        // the inferred one (keeping declared params) and keep one entry.
        if (hasDeclaredContracts) {
            auto& sigs = m_userSignatures[def.name];
            // Replace the placeholder declared sig with the fully-checked one.
            if (declared && !signatures.empty()) {
                auto placeholder =
                    std::find_if(sigs.begin(), sigs.end(), [&](const Signature& candidate) {
                        // Another module's same-named function is not this
                        // one's placeholder, however alike their parameters.
                        if (candidate.declaringModule != m_currentModulePath) {
                            return false;
                        }
                        if (candidate.params.size() != declared->params.size()) {
                            return false;
                        }
                        for (size_t i = 0; i < candidate.params.size(); ++i) {
                            if (!typesEqual(candidate.params[i], declared->params[i])) {
                                return false;
                            }
                        }
                        return true;
                    });
                auto checkedInterface = signatures[0];
                const bool hasInlineParamContract =
                    !def.clauses.empty() &&
                    std::any_of(
                        def.clauses[0].params.begin(), def.clauses[0].params.end(),
                        [](const auto& param) { return param.type && *param.type; });
                if (hasInlineParamContract) {
                    // The standalone annotation is the public relationship
                    // (notably A -> A for IO.inspect), while an inline trait
                    // annotation supplies the implementation's dictionary
                    // constraint. Do not erase the declared relationship with
                    // the narrower body-checking parameter type.
                    checkedInterface = *declared;
                    checkedInterface.requiredParams = signatures[0].requiredParams;
                    checkedInterface.isFoul = signatures[0].isFoul;
                    checkedInterface.paramNames = signatures[0].paramNames;
                }
                publishable.push_back(checkedInterface);
                if (placeholder != sigs.end()) {
                    *placeholder = checkedInterface;
                } else {
                    sigs.push_back(std::move(checkedInterface));
                }
            } else if (!signatures.empty()) {
                // Several same-arity contracts leave `declared` null by
                // multiplicity (Integer.parse radix:/culture:): the body
                // still checked fine, so append its signature for call
                // sites — but only where a sibling already published.
                // Never assign here: that would wipe the pre-pass
                // contracts a single-body overload set like FS.File.open
                // resolves against. An arity no contract declares keeps
                // its silent treatment (the annotation/body warning above
                // already spoke).
                const auto arity =
                    def.clauses.empty() ? size_t(0) : def.clauses.front().params.size();
                size_t matching = 0;
                if (scopedDeclared != m_scopedDeclaredSignatures.end()) {
                    for (const auto& contract : scopedDeclared->second) {
                        if (contract.params.size() == arity && ++matching > 1) {
                            break;
                        }
                    }
                }
                if (matching > 1) {
                    for (auto& sig : signatures) {
                        m_userSignatures[def.name].push_back(sig);
                    }
                    if (!m_currentModulePath.empty()) {
                        const auto key = kex::mangle::qualify(m_currentModulePath, def.name);
                        if (m_qualifiedPublished.contains(key)) {
                            for (const auto& sig : signatures) {
                                m_userSignatures[key].push_back(sig);
                            }
                        }
                    }
                }
            }
        } else {
            publishable = signatures;
            // The first check of this module's function of the name replaces
            // what stood in for it until now; a further one (a typed overload)
            // joins it. Another module's functions of the name stay: replaced
            // too, a `using`'s private `post` hid the `post` of the next.
            auto& known = m_userSignatures[def.name];
            const auto own = m_currentModulePath.empty()
                                 ? def.name
                                 : kex::mangle::qualify(m_currentModulePath, def.name);
            if (m_checkedFunctions.insert(own).second) {
                std::erase_if(known, [&](const Signature& signature) {
                    return signature.declaringModule == m_currentModulePath;
                });
            }
            known.insert(
                known.end(), std::make_move_iterator(signatures.begin()),
                std::make_move_iterator(signatures.end()));
        }
        publishQualifiedSignatures(def.name, publishable);
    }
    m_declarationImports = std::move(savedDeclarationImports);
}

// A module function is also reachable QUALIFIED (`M.lines("x")`), which checks
// as the call name `M.lines` — but its signatures were only ever filed under
// the bare `lines`, so every qualified call came back Unknown. A declared
// result type then bought nothing: `let n: Integer = M.lines("x")` passed with
// `lines : String -> [String]?` in plain sight.
//
// It is not a lookup fallback to the bare name: two modules may each define
// `lines`, and only this module's belongs under this key.
auto TypeChecker::publishQualifiedSignatures(
    const std::string& name, const std::vector<Signature>& signatures) -> void {
    if (m_currentModulePath.empty() || signatures.empty()) {
        return;
    }
    const auto key = kex::mangle::qualify(m_currentModulePath, name);
    // Only THIS definition's signatures: `Date.parse` and `Time.parse` share
    // the bare name `parse`, and publishing the accumulated set gave Date's
    // qualified key Time's result type.
    if (m_qualifiedPublished.insert(key).second) {
        // The first checked definition replaces the declared contracts of its
        // own arities only. The others stay until their definitions publish:
        // `frob(a, b)` checked first wiped `frob : Integer -> String` and
        // `frob : String -> String`, and every one-argument call was refused
        // (kexhq/kex#619).
        auto& existing = m_userSignatures[key];
        std::erase_if(existing, [&](const Signature& declared) {
            return std::any_of(signatures.begin(), signatures.end(), [&](const Signature& checked) {
                return checked.params.size() == declared.params.size();
            });
        });
        existing.insert(existing.end(), signatures.begin(), signatures.end());
    } else {
        for (const auto& signature : signatures) {
            m_userSignatures[key].push_back(signature);
        }
    }
}

// A module-scoped `make` is visible only where its module is: inside the module
// itself (or one nested in it), or under a `using` that names it — top-level or
// the lexical `using M do ... end` form, both of which land in
// m_declarationImports for the enclosing declaration. A top-level `make` (empty
// module) stays global, and so does everything reached through an imported
// INTERFACE: the prelude is always imported, and its interface signatures never
// carry a makeModule.
//
// Before this, a `make` inside a module was visible everywhere with no `using`
// at all — the one module member that was not import-gated
// (spec/module_scoped_make.kex).
// Is the code being checked inside `module`, or inside one nested within it?
// An empty owner is the top level, which everything in the file shares.
auto TypeChecker::withinModule(const std::string& module) const -> bool {
    if (module.empty()) {
        return true;
    }
    return m_currentModulePath == module || m_currentModulePath.rfind(module + ".", 0) == 0;
}

auto TypeChecker::privateElsewhere(const std::string& name) const -> bool {
    const auto suffix = "\n" + name;
    return std::any_of(
        m_privateFreeFunctions.begin(), m_privateFreeFunctions.end(), [&](const std::string& key) {
            return key.size() > suffix.size() && key.ends_with(suffix) &&
                   !withinModule(key.substr(0, key.size() - suffix.size()));
        });
}

auto TypeChecker::makeModuleVisible(const std::string& module) const -> bool {
    if (module.empty()) {
        return true;
    }
    // Inside the defining module, or one nested within it.
    if (m_currentModulePath == module || m_currentModulePath.rfind(module + ".", 0) == 0) {
        return true;
    }
    // `using A` also brings `A.B`'s members into scope, matching how a
    // qualified member of a nested module resolves. The lexical
    // `using M do ... end` form counts as the declaration's own does.
    const auto names = [&](const ImportSelection& import) {
        return import.module == module || import.module.rfind(module + ".", 0) == 0 ||
               module.rfind(import.module + ".", 0) == 0;
    };
    for (const auto& frame : m_importScopeStack) {
        if (std::any_of(frame.begin(), frame.end(), names)) {
            return true;
        }
    }
    return std::any_of(m_declarationImports.begin(), m_declarationImports.end(), names);
}

auto TypeChecker::hiddenMakeTaking(const std::string& name, const std::vector<TypePtr>& argTypes)
    -> std::string {
    const auto functions = m_receiverSignatures.find(name);
    if (functions == m_receiverSignatures.end() || argTypes.empty()) {
        return {};
    }
    const auto receiver = resolve(argTypes.front());
    std::string hidden;
    for (const auto& function : functions->second) {
        if (function.makeModule.empty() || makeModuleVisible(function.makeModule) ||
            function.params.empty()) {
            continue;
        }
        const auto required = function.requiredParams.value_or(function.params.size());
        if (argTypes.size() < required || argTypes.size() > function.params.size()) {
            continue;
        }
        // A make for its module's own type travels with that type's values.
        const auto declared = resolve(function.params.front());
        if (const auto* named = std::get_if<NamedType>(&declared->kind);
            named && named->name.starts_with(function.makeModule + ".")) {
            continue;
        }
        if (!argMatchesParam(receiver, declared)) {
            continue;
        }
        if (hidden.empty() || function.makeModule < hidden) {
            hidden = function.makeModule;
        }
    }
    return hidden;
}

auto TypeChecker::freeFunctionVisible(const std::string& module, const std::string& name) const
    -> bool {
    if (withinModule(module)) {
        return true;
    }
    if (m_privateFreeFunctions.contains(module + "\n" + name)) {
        return false;
    }
    const auto admits = [&](const ImportSelection& import) {
        if (import.module != module) {
            return false;
        }
        // `as:` binds the module to a name and brings none of its names in.
        if (!resolve_core::usingImportsNames(import.alias, import.onlyNames)) {
            return false;
        }
        if (!import.onlyNames.empty() &&
            std::find(import.onlyNames.begin(), import.onlyNames.end(), name) ==
                import.onlyNames.end()) {
            return false;
        }
        return std::find(import.exceptNames.begin(), import.exceptNames.end(), name) ==
               import.exceptNames.end();
    };
    for (const auto& frame : m_importScopeStack) {
        for (const auto& import : frame) {
            if (admits(import)) {
                return true;
            }
        }
    }
    return std::any_of(m_declarationImports.begin(), m_declarationImports.end(), admits);
}

auto TypeChecker::rejectUndeclaredMakeTarget(const ast::MakeDef& def) -> void {
    const auto written = kex::writtenMakeTarget(def.target, kex::StructuralTarget::Excluded);
    if (!written || written->parts.empty()) {
        return; // `make [T]`, `make {K: V}`, a union: shapes, not names
    }
    const auto dotted = written->dotted();
    const auto& last = written->parts.back();
    if (builtinType(last) || isPrimitiveTypeName(last) || m_declaredBeforeMakes.count(dotted) ||
        m_declaredBeforeMakes.count(last) || m_capabilities.count(dotted) ||
        m_localModules.count(dotted) || m_importedModulePaths.count(dotted) ||
        m_traits.lookup(dotted)) {
        return;
    }
    // Resolved, the target names a type by its identity: a record or sum type
    // of a module (`make Tcp.Conn` in `Wire` is `Wire.Tcp.Conn`), an alias,
    // or an imported one.
    const auto resolved = m_currentMakeType ? resolve(m_currentMakeType) : nullptr;
    const auto* named = resolved ? std::get_if<NamedType>(&resolved->kind) : nullptr;
    if (!named) {
        return; // a primitive, a list, a function: never a typo of a name
    }
    const auto& identity = named->name;
    if (m_recordFields.count(identity) || m_adtVariants.count(identity) ||
        m_moduleTypeIdentities.count(identity) || m_declaredAliases.count(identity) ||
        m_traits.lookup(identity) ||
        (m_importedInterfaces && (m_importedInterfaces->typeNames.count(identity) ||
                                  m_importedInterfaces->typeNames.count(last)))) {
        return;
    }
    error(diag::Code::UnknownType, def.target->location, {{"name", dotted}});
}

// What a receiver is, whatever it holds: `[Integer]` and the prelude's `[X]`
// are both a List. Empty for one that names no type (a variable, a trait).
static auto receiverHead(const TypePtr& type) -> std::string {
    if (!type) {
        return {};
    }
    if (std::holds_alternative<ListType>(type->kind)) {
        return "List";
    }
    if (std::holds_alternative<MapType>(type->kind)) {
        return "Map";
    }
    if (!std::holds_alternative<NamedType>(type->kind) && !isConcreteValue(type)) {
        return {};
    }
    return typeToString(headShapeOf(type));
}

// A program giving a type a function the prelude already gives it — same name,
// arguments the two cannot tell apart — defines it twice, which the prelude
// itself may not do (receiver_conflicts). The backends disagreed on which
// one runs: the walker ran the prelude's `abs` and BEAM the program's own
// (kexhq/kex#637). An overload on another argument type (`<(other:
// Integer)` beside the prelude's `<` on two Measures) is a different function.
//
// `own` is the function as the checker registered it, receiver first, when it
// has; `arity` counts the receiver.
auto TypeChecker::rejectRedefinedImport(
    const ast::FunctionDef& function,
    const TypePtr& receiver,
    const Signature* own,
    std::size_t arity,
    bool checkOrphan) -> bool {
    const auto head = receiverHead(resolve(receiver));
    // Whether some value could be passed to both: `left` is this program's. A
    // generic parameter takes any value that fits it: `[Book]` is no
    // `X -> Number`, so a `sum` taking one is not the prelude's.
    const auto overlaps = [&](const TypePtr& left, const TypePtr& right) {
        const auto a = resolve(left);
        const auto b = resolve(right);
        if (!isConcreteValue(a)) {
            return true;
        }
        return argMatchesParam(a, b) || (isConcreteValue(b) && argMatchesParam(b, a));
    };
    // Whether any of `types`, type arguments included, is one this program
    // declares: a record, a sum type or a distinct type of its own.
    const auto mentionsProgramType = [&](const std::vector<TypePtr>& types) {
        bool found = false;
        const auto visit = [&](const auto& self, const TypePtr& type) -> void {
            const auto resolved = resolve(type);
            if (found || !resolved) {
                return;
            }
            if (const auto* named = std::get_if<NamedType>(&resolved->kind)) {
                const auto declared = m_adtDeclarations.find(named->name);
                found = m_programRecords.contains(named->name) ||
                        m_programDistinctTypes.contains(named->name) ||
                        (declared != m_adtDeclarations.end() &&
                         !kex::isStandardLibrarySource(declared->second.file));
            }
            mapTypeChildren(resolved, [&](const TypePtr& child) {
                self(self, child);
                return child;
            });
        };
        for (const auto& type : types) {
            visit(visit, type);
        }
        return found;
    };
    for (const auto* imported : importedCandidates(function.name)) {
        const auto& signature = imported->signature;
        if (signature.params.empty()) {
            continue;
        }
        const auto least = signature.requiredParams.value_or(signature.params.size());
        if (arity < least || arity > signature.params.size()) {
            continue;
        }
        if (receiverHead(resolve(signature.params.front())) != head) {
            continue;
        }
        // The receiver with its arguments, as every other parameter: a `/`
        // on `Measure<Currency>` beside the prelude's on a Duration
        // (`Measure<Quantity.Time>`) is a second overload, not the same
        // function twice. Comparing only the head `Measure` stopped a
        // program from declaring its own dimension's products
        // (docs/typechecker-hm-plan.md §8.1, fix 1).
        bool indistinct = overlaps(receiver, signature.params.front());
        for (std::size_t i = 1; own && indistinct && i < arity; ++i) {
            indistinct = overlaps(own->params[i], signature.params[i]);
        }
        if (!indistinct) {
            // Coherence (§8.1, fix 2): an overload of another module's
            // name belongs to a module that declares one of its operand
            // types, so two libraries cannot give one product two
            // answers. The orphan rule, for overloads.
            if (checkOrphan && own && !mentionsProgramType(own->params)) {
                error(
                    diag::Code::OrphanOverload, function.location,
                    {{"name", function.name}, {"receiver", typeToString(resolve(receiver))}});
                return true;
            }
            continue;
        }
        if (imported->backendModule != names::kPreludeModule) {
            continue;
        }
        error(
            diag::Code::RedefinesPreludeFunction, function.location,
            {{"name", function.name}, {"receiver", head}});
        return true;
    }
    return false;
}

// The same for a function declared outside `make`: `let f(a: Integer, b)` and
// `let f(b)` in `make Integer` are one function, and `f(a, b)` and `a.f(b)` one
// call. Unrefused, `f(a, b)` ran the program's and `a.f(b)` the prelude's.
auto TypeChecker::rejectRedefinedImports(
    const ast::FunctionDef& def, const std::vector<Signature>& signatures) -> void {
    if (!m_importedInterfaces || kex::isStandardLibrarySource(def.location.file)) {
        return;
    }
    // A program's own `assert` is its own (spec/own_assert_shadows_builtin).
    if (names::testBuiltinNamed(def.name)) {
        return;
    }
    for (const auto& signature : signatures) {
        // A bare variable or trait says nothing about which type it is on.
        if (signature.params.empty() || receiverHead(resolve(signature.params.front())).empty()) {
            continue;
        }
        if (rejectRedefinedImport(
                def, signature.params.front(), &signature, signature.params.size(), false)) {
            return;
        }
    }
}

auto TypeChecker::rejectRedefinedImports(const ast::MakeDef& def) -> void {
    if (!m_currentMakeType || !m_importedInterfaces) {
        return;
    }
    const auto head = typeToString(headShapeOf(resolve(m_currentMakeType)));
    const auto check = [&](const ast::FunctionDef& function) {
        if (function.clauses.empty()) {
            return;
        }
        // The standard library's own: there the declaration IS the import.
        if (kex::isStandardLibrarySource(function.location.file)) {
            return;
        }
        // The receiver, written as an `@`-pattern first or left implicit.
        const auto& params = function.clauses.front().params;
        const bool receiverWritten =
            !params.empty() && params.front().pattern &&
            std::holds_alternative<ast::ThisPattern>((*params.front().pattern)->kind);
        const auto arity = params.size() + (receiverWritten ? 0 : 1);
        // This function as the checker registered it, when it has.
        const Signature* own = nullptr;
        if (const auto registered = m_receiverSignatures.find(function.name);
            registered != m_receiverSignatures.end()) {
            for (const auto& signature : registered->second) {
                if (signature.params.size() == arity &&
                    signature.makeModule == m_currentModulePath &&
                    typeToString(headShapeOf(resolve(signature.params.front()))) == head) {
                    own = &signature;
                }
            }
        }
        rejectRedefinedImport(function, m_currentMakeType, own, arity, true);
    };
    for (const auto& item : def.body) {
        if (const auto* fn = std::get_if<std::unique_ptr<ast::FunctionDef>>(&item); fn && *fn) {
            check(**fn);
        } else if (const auto* block = std::get_if<std::unique_ptr<ast::VisibilityBlock>>(&item);
                   block && *block) {
            for (const auto& inner : (*block)->items) {
                if (const auto* innerFn = std::get_if<std::unique_ptr<ast::FunctionDef>>(&inner);
                    innerFn && *innerFn) {
                    check(**innerFn);
                }
            }
        }
    }
}

auto TypeChecker::checkMakeDef(const ast::MakeDef& def) -> void {
    auto savedDeclarationImports = m_declarationImports;
    if (auto imports = m_makeImports.find(&def); imports != m_makeImports.end()) {
        m_declarationImports = imports->second;
    }
    auto outerFunctionTypes = std::exchange(m_makeFunctionTypes, {});
    pushScope();
    bool wasInMakeBlock = m_inMakeBlock;
    auto prevMakeType = m_currentMakeType;
    auto prevMakeModule = m_currentMakeModule;
    m_inMakeBlock = true;
    // A `make` inside a module belongs to it, and is import-gated with it.
    m_currentMakeModule = m_currentModulePath;
    // Preserve the complete receiver type. This keeps primitive targets
    // canonical (Bool is PrimitiveType::Bool), retains Map/List structure,
    // and carries generic arguments for ADT/record receiver functions.
    m_currentMakeType.reset();
    auto prevMakeTargetVars = std::move(m_currentMakeTargetVars);
    m_currentMakeTargetVars.clear();
    auto prevMakeBounds = std::exchange(m_currentMakeBounds, makeReceiverBounds(def));
    auto prevMakeHoles = std::exchange(m_currentMakeHoles, ast::makeTypeLambdaHoles(def));
    if (!m_currentMakeBounds.empty()) {
        m_makeConformances[&def].bounds = m_currentMakeBounds;
    }
    if (def.target) {
        m_currentMakeType = resolveTypeExpr(*def.target, m_currentMakeTargetVars);
        m_makeTargetIdentities[&def] =
            makeOwnerNames(def.target, resolve(m_currentMakeType), [this](const TypePtr& type) {
                return typeValueOwner(type);
            });
        rejectUndeclaredMakeTarget(def);
    }
    rejectRedefinedImports(def);
    // One nothing defines is reported as that (validateDeclarations).
    const auto statesReceiver = [&](const std::unique_ptr<ast::TypeAnnotation>& annotation) {
        if (annotation && m_receiverlessSignatures.contains(annotation.get()) &&
            m_definedReceiverKeys.contains(annotation->name)) {
            error(
                diag::Code::MakeSignatureWithoutReceiver, annotation->location,
                {{"name", annotation->name}});
        }
    };
    for (const auto& item : def.body) {
        if (const auto* annotation = std::get_if<std::unique_ptr<ast::TypeAnnotation>>(&item)) {
            statesReceiver(*annotation);
        } else if (const auto* visibility =
                       std::get_if<std::unique_ptr<ast::VisibilityBlock>>(&item);
                   visibility && *visibility) {
            for (const auto& inner : (*visibility)->items) {
                if (const auto* hidden =
                        std::get_if<std::unique_ptr<ast::TypeAnnotation>>(&inner)) {
                    statesReceiver(*hidden);
                }
            }
        }
    }
    for (const auto& item : def.body) {
        std::visit(
            [this](const auto& node) {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, std::unique_ptr<ast::FunctionDef>>) {
                    checkFunctionDef(*node);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::VisibilityBlock>>) {
                    // A `private do ... end` block is checked as the rest are:
                    // visibility is not a type-system concept, and every make
                    // function is registered before any body is checked.
                    if (node) {
                        for (const auto& inner : node->items) {
                            if (const auto* fn =
                                    std::get_if<std::unique_ptr<ast::FunctionDef>>(&inner)) {
                                if (*fn) {
                                    checkFunctionDef(**fn);
                                }
                            }
                        }
                    }
                }
            },
            item);
    }
    m_inMakeBlock = wasInMakeBlock;
    m_currentMakeType = prevMakeType;
    m_currentMakeModule = std::move(prevMakeModule);
    m_currentMakeTargetVars = std::move(prevMakeTargetVars);
    m_currentMakeHoles = std::move(prevMakeHoles);
    m_currentMakeBounds = std::move(prevMakeBounds);
    popScope();
    noteRivalFunctions();
    m_makeFunctionTypes = std::move(outerFunctionTypes);

    checkTraitImplementation(def);
    m_declarationImports = std::move(savedDeclarationImports);
}

// A trait's default bodies are checked as `make` functions: `this` is any value
// claiming the trait, and their calls are decided as every other
// body's are (lowering emits each default once per claiming type).
auto TypeChecker::checkTraitDef(const ast::TraitDef& def) -> void {
    pushScope();
    const bool wasInMakeBlock = m_inMakeBlock;
    auto prevMakeType = m_currentMakeType;
    auto prevMakeModule = m_currentMakeModule;
    m_inMakeBlock = true;
    m_currentMakeModule = m_currentModulePath;
    // `This`, as the trait's own signatures leave it.
    m_currentMakeType = Type::named(names::kThisType);
    auto prevMakeBounds = std::exchange(m_currentMakeBounds, {});
    const auto* outerTrait = std::exchange(
        m_currentTrait, m_traits.get(kex::traitIdentity(m_currentModulePath, def.name)));
    for (const auto& item : def.body) {
        if (const auto* fn = std::get_if<std::unique_ptr<ast::FunctionDef>>(&item); fn && *fn) {
            checkFunctionDef(**fn);
        }
    }
    m_currentTrait = outerTrait;
    m_inMakeBlock = wasInMakeBlock;
    m_currentMakeType = std::move(prevMakeType);
    m_currentMakeBounds = std::move(prevMakeBounds);
    m_currentMakeModule = std::move(prevMakeModule);
    popScope();
}

auto TypeChecker::checkTraitImplementation(const ast::MakeDef& def) -> void {
    m_owedFunctions.erase(&def);
    if (def.implements.empty()) {
        return;
    }

    // Extract the type name from the make target.
    std::string typeName;
    if (const auto name = writtenMakeTarget(def.target, StructuralTarget::Excluded);
        name && name->parts.size() == 1) {
        typeName = name->parts[0];
    }

    // Collect function names and their foul status from this make block, and
    // how many arguments each clause takes: at least its parameters without a
    // default, at most all of them, a receiver pattern (`@Watt`) not counted.
    std::unordered_map<std::string, bool> provided; // name -> isFoul
    struct Takes {
        std::size_t least = 0;
        std::size_t most = 0;
    };
    std::unordered_map<std::string, std::vector<Takes>> takes;
    for (const auto& item : def.body) {
        std::visit(
            [&](const auto& node) {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, std::unique_ptr<ast::FunctionDef>>) {
                    if (node) {
                        provided[node->name] = node->isFoul;
                        for (const auto& clause : node->clauses) {
                            const auto& params = clause.params;
                            const bool receiverPattern = ast::takesReceiverPattern(clause);
                            Takes clauseTakes;
                            for (std::size_t i = receiverPattern ? 1 : 0; i < params.size(); ++i) {
                                ++clauseTakes.most;
                                if (!params[i].defaultValue) {
                                    ++clauseTakes.least;
                                }
                            }
                            takes[node->name].push_back(clauseTakes);
                        }
                    }
                }
            },
            item);
    }

    // The claims as written, then each trait they build on that none of them
    // names: `implement: Monad` holds the type to Functor's `map` as well. An
    // implied one is named by its identity, already resolved.
    std::vector<std::pair<std::string, bool>> claims;
    for (const auto& written : def.implements) {
        claims.emplace_back(written, false);
    }
    std::set<std::string> claimedTraits;
    for (std::size_t claim = 0; claim < claims.size(); ++claim) {
        const auto written = claims[claim].first;
        const bool implied = claims[claim].second;
        // A qualified trait or capability (`implement: Harmat.Connection`)
        // is a module reference like any other: when it is the only one a
        // file makes, discovery must still load the module declaring it, or
        // checking that file alone — as the language server does — reports
        // a trait the whole program knows perfectly well.
        if (!implied && written.find('.') != std::string::npos) {
            recordWithOwner(m_referencedModules, written);
        }
        std::vector<std::string> candidates;
        const auto traitName =
            implied
                ? written
                : resolveTraitReference(written, m_currentModulePath, nullptr, true, &candidates);
        const TraitDef* trait = m_traits.get(traitName);
        if (implied && (!trait || claimedTraits.contains(traitName))) {
            continue;
        }
        if (trait && !claimedTraits.insert(traitName).second) {
            m_resolvedTraits[&def].push_back(traitName);
            continue;
        }
        if (trait) {
            for (const auto& required : m_traits.requiredClosure(traitName)) {
                claims.emplace_back(required, true);
            }
        }
        if (!trait) {
            if (candidates.size() > 1) {
                std::string listed;
                for (const auto& candidate : candidates) {
                    listed += (listed.empty() ? "`" : ", `") + candidate + "`";
                }
                error(
                    diag::Code::AmbiguousTrait, def.location,
                    {{"name", written}, {"candidates", listed}});
            } else {
                error(diag::Code::UnknownTrait, def.location, {{"name", written}});
            }
            // Unresolved stays empty so the recorded list aligns with
            // `def.implements` by index; the lowerer skips it as a miss.
            m_resolvedTraits[&def].push_back({});
            continue;
        }
        if (!implied) {
            m_resolvedTraits[&def].push_back(traitName);
        }
        checkImplementingKind(def, *trait, written);
        const auto shownType = typeName.empty() ? std::string{"?"} : typeName;
        const auto definedElsewhere = [&](const std::string& function) {
            if (!def.target) {
                return false;
            }
            std::unordered_map<std::string, TypePtr> vars;
            const bool reporting = m_reportUnknownTypes;
            m_reportUnknownTypes = false;
            const auto key = ownTargetKey(resolveTypeExpr(*def.target, vars));
            m_reportUnknownTypes = reporting;
            if (const auto own = m_ownFunctionsByTarget.find(key);
                own != m_ownFunctionsByTarget.end()) {
                const auto prefix = function + "/";
                const auto found = own->second.lower_bound(prefix);
                if (found != own->second.end() && found->starts_with(prefix)) {
                    return true;
                }
            }
            // Or an imported unit's block for the same type: an opt-in
            // module may claim a trait for a type the prelude declares,
            // whose function the prelude already defines (`make ParseError<T>,
            // implement: Errorable do end` in Errorable, with `message` beside
            // ParseError in the prelude).
            if (!m_importedInterfaces) {
                return false;
            }
            const auto imported = m_importedInterfaces->receiverFunctions.find(function);
            if (imported == m_importedInterfaces->receiverFunctions.end()) {
                return false;
            }
            // A block written for a module's type through its alias (`make
            // NumberParseError<T>` for `NumberParseError.NumberParseError<T>`)
            // is that type's.
            const auto sameType = [&](const std::string& name) {
                return name == key || (!name.empty() && aliasedModuleType(name) == key);
            };
            return std::any_of(
                imported->second.begin(), imported->second.end(),
                [&](const ImportedFunction& candidate) {
                    if (sameType(candidate.implementationHead)) {
                        return true;
                    }
                    if (candidate.signature.params.empty() || !candidate.signature.params[0]) {
                        return false;
                    }
                    const auto* receiver =
                        std::get_if<NamedType>(&resolve(candidate.signature.params[0])->kind);
                    return (receiver && sameType(receiver->name)) ||
                           ownTargetKey(candidate.signature.params[0]) == key;
                });
        };
        std::set<std::pair<std::string, std::size_t>> reportedArities;
        for (const auto& req : ownRequirements(*trait)) {
            auto it = provided.find(req.name);
            if (it == provided.end()) {
                // Another block of the type may define it: `make Result<_, E>,
                // implement: Functor do end` only says which argument varies,
                // and the `map` of `make Result<X, E>` is the one it means.
                if (definedElsewhere(req.name)) {
                    continue;
                }
                // A requirement the trait gives a body (`into : ...` beside `let
                // into(f) = ...`) is a default.
                if (std::find(trait->defaultBodies.begin(), trait->defaultBodies.end(), req.name) !=
                    trait->defaultBodies.end()) {
                    continue;
                }
                // The receiver is never among a requirement's parameters, but
                // under `trait Functor<F<_>>` it is written first (`F<A>`), and
                // `describe : () -> String` takes nothing.
                std::vector<TypePtr> owedParams = req.params;
                if (!owedParams.empty() && owedParams[0] &&
                    std::holds_alternative<TypeApp>(resolve(owedParams[0])->kind)) {
                    owedParams.erase(owedParams.begin());
                }
                if (owedParams.size() == 1) {
                    const auto only = owedParams[0] ? resolve(owedParams[0]) : Type::unknown();
                    const auto* tuple = std::get_if<TupleType>(&only->kind);
                    if ((tuple && tuple->elements.empty()) || typesEqual(only, Type::voidType())) {
                        owedParams.clear();
                    }
                }
                OwedFunction owed{req.name, written, req.isFoul, {}, {}};
                for (const auto& param : owedParams) {
                    owed.params.push_back(param ? typeToString(resolve(param)) : "");
                }
                if (req.result && !isUndetermined(resolve(req.result))) {
                    owed.result = typeToString(resolve(req.result));
                }
                m_owedFunctions[&def].push_back(std::move(owed));
                error(
                    diag::Code::MissingRequiredFunction, def.location,
                    {{"type", shownType}, {"trait", written}, {"function", req.name}});
            } else if (req.isFoul && !it->second) {
                error(
                    diag::Code::RequiredFunctionNotFoul, def.location,
                    {{"type", shownType}, {"trait", written}, {"function", req.name}});
            } else if (const auto clauses = takes.find(req.name);
                       clauses != takes.end() &&
                       !(req.params.empty() &&
                         (!req.result || isUndetermined(resolve(req.result))))) {
                // A stand-in taking fewer or more arguments than the requirement
                // passed the name check, and failed at run time (#793): `send`
                // required with `to` and `body`, stood in for by `send(to)`.
                // The receiver is never among a requirement's parameters (a
                // `This` there is the other operand: `combine :> This ->
                // This`), and `describe : () -> String` takes nothing.
                std::size_t wanted = req.params.size();
                // Under `trait Functor<F<_>>` the receiver is written: a first
                // parameter `F<A>` is the value the function is called on.
                if (wanted > 0 && req.params[0] &&
                    std::holds_alternative<TypeApp>(resolve(req.params[0])->kind)) {
                    --wanted;
                }
                if (wanted == 1) {
                    const auto only = req.params[0] ? resolve(req.params[0]) : Type::unknown();
                    const auto* tuple = std::get_if<TupleType>(&only->kind);
                    if ((tuple && tuple->elements.empty()) || typesEqual(only, Type::voidType())) {
                        wanted = 0;
                    }
                }
                const bool fits =
                    std::any_of(clauses->second.begin(), clauses->second.end(), [&](Takes t) {
                        return t.least <= wanted && wanted <= t.most;
                    });
                // One report per arity: `open` is required in four modes at
                // three arguments, and one missing block form is one error.
                if (!fits && reportedArities.insert({req.name, wanted}).second) {
                    error(
                        diag::Code::RequiredArity, def.location,
                        {{"type", shownType},
                         {"trait", written},
                         {"function", req.name},
                         {"expected", std::to_string(wanted)},
                         {"actual", std::to_string(clauses->second.front().most)}});
                }
            }
        }
        // Register so satisfies() / argMatchesParam can verify trait usage.
        auto keys = conformanceKeys(def, typeName);
        // `make TimeUnit` for `type TimeUnit = TimeUnit.TimeUnit` claims for
        // the module's type, whose values those are.
        if (const auto aliased = aliasedModuleType(typeName); !aliased.empty()) {
            keys.push_back(aliased);
        }
        for (const auto& key : keys) {
            registerConformance(def, key, traitName);
        }
        // What an interface exports for it: the keys, and the bounds.
        auto& exported = m_makeConformances[&def];
        exported.keys = std::move(keys);
        exported.bounds = makeReceiverBounds(def);
    }
}

auto TypeChecker::checkMainBlock(const ast::MainBlock& block) -> void {
    const bool wasInSyntheticMain = m_inSyntheticMain;
    m_inSyntheticMain = block.synthetic;
    struct Restore {
        bool& flag;
        bool saved;
        ~Restore() {
            flag = saved;
        }
    } restore{m_inSyntheticMain, wasInSyntheticMain};
    auto savedDeclarationImports = m_declarationImports;
    if (auto imports = m_mainImports.find(&block); imports != m_mainImports.end()) {
        m_declarationImports = imports->second;
    }
    if (!block.synthetic) {
        pushScope();
    }
    for (size_t i = 0; i < block.params.size(); i++) {
        const auto& param = block.params[i];
        if (param.name.has_value() && *param.name != "_") {
            TypePtr type = (i == 0)   ? Type::list(Type::string())
                           : (i == 1) ? Type::map(Type::string(), Type::string())
                                      : freshTypeVar();
            defineVar(
                *param.name, std::move(type),
                {false, false, param.location.line, param.location.column});
            if (m_recordsNames && param.location.line > 0) {
                m_bindingSites.emplace_back(*param.name, param.location);
            }
        }
        if (param.pattern) {
            bindPatternVars(**param.pattern);
        }
    }
    const auto bound = bodyBindings();
    inferBody(block.body);
    if (block.rescue) {
        checkRescue(*block.rescue, block.synthetic ? nullptr : &bound);
    }
    if (!block.synthetic) {
        popScope();
    }
    m_declarationImports = std::move(savedDeclarationImports);
}

auto TypeChecker::inferScopedBody(const std::vector<ast::ExprPtr>& body, const TypePtr& expected)
    -> TypePtr {
    pushScope();
    auto type = inferBody(body, expected);
    popScope();
    return type;
}

auto TypeChecker::inferBody(const std::vector<ast::ExprPtr>& body, const TypePtr& expected)
    -> TypePtr {
    TypePtr lastType = Type::voidType();
    for (const auto& expr : body) {
        if (!expr) {
            continue;
        }
        markThreadedBlocks(*expr);
        // Only the last expression is the body's value.
        lastType = inferValue(*expr, &expr == &body.back() ? expected : nullptr);
    }
    return lastType;
}

auto TypeChecker::inferValue(const ast::Expr& expr, const TypePtr& expected) -> TypePtr {
    const bool passesOn = std::holds_alternative<ast::MatchExpr>(expr.kind) ||
                          std::holds_alternative<ast::IfExpr>(expr.kind) ||
                          std::holds_alternative<ast::ThenElseExpr>(expr.kind) ||
                          std::holds_alternative<ast::BlockExpr>(expr.kind) ||
                          std::holds_alternative<ast::ListExpr>(expr.kind) || holdsFunction(expr);
    if (!expected || !passesOn) {
        return inferExpr(expr);
    }
    const auto outer = std::exchange(m_branchExpectation, expected);
    auto type = inferExpr(expr);
    m_branchExpectation = outer;
    return type;
}

auto TypeChecker::importedCandidateSignatures(const std::string& name) const
    -> std::vector<Signature> {
    std::vector<Signature> result;
    for (const auto* function : importedCandidates(name)) {
        result.push_back(function->signature);
    }
    return result;
}

auto TypeChecker::importedHintSignatures(const std::string& name, const TypePtr& receiver) const
    -> std::vector<Signature> {
    // Through a receiver, a function of a module no `using` brings in is
    // reached by a value of that module's type (`s.filter` on a Stream).
    // Left out, `s.filter(~isPrime?)` got no hint, the capture went untyped,
    // and any function passed.
    std::vector<Signature> result;
    for (const auto* function : importedCandidates(name, receiver)) {
        result.push_back(function->signature);
    }
    return result;
}

auto TypeChecker::importedCandidates(const std::string& name, const TypePtr& receiver) const
    -> std::vector<const ImportedFunction*> {
    std::vector<const ImportedFunction*> result;
    if (!m_importedInterfaces) {
        return result;
    }
    if (kex::mangle::hasScope(name)) {
        auto module = m_importedInterfaces->modules.find(kex::mangle::scopeOf(name));
        if (module != m_importedInterfaces->modules.end()) {
            if (auto functions = module->second.exports.find(kex::mangle::memberOf(name));
                functions != module->second.exports.end()) {
                for (const auto& function : functions->second) {
                    result.push_back(&function);
                }
            }
        }
        return result;
    }
    if (auto functions = m_importedInterfaces->receiverFunctions.find(name);
        functions != m_importedInterfaces->receiverFunctions.end()) {
        for (const auto& function : functions->second) {
            if (importedFunctionVisible(function, /*throughReceiver=*/true, receiver)) {
                result.push_back(&function);
            }
        }
    }
    for (const auto& [_, module] : m_importedInterfaces->modules) {
        if (!module.automaticImport) {
            continue;
        }
        if (auto functions = module.exports.find(name); functions != module.exports.end()) {
            for (const auto& function : functions->second) {
                result.push_back(&function);
            }
        }
    }
    return result;
}

auto TypeChecker::usingImportedFunctions(const std::string& name, bool asFunction) const
    -> std::vector<const ImportedFunction*> {
    std::vector<const ImportedFunction*> result;
    if (!m_importedInterfaces) {
        return result;
    }
    for (const auto& [moduleName, module] : m_importedInterfaces->modules) {
        // A module of this program keeps its own signatures. The prelude's own
        // modules are offered for a bare call elsewhere (checkCallCore); on a
        // receiver a `using` brings their functions in here, as it does any
        // module's: `xs.traverse { … }` under `using Algebra` was left untyped
        // where the module was not compiled for the program, and the walker,
        // told no type for its `F`, found no `F.wrap` (kexhq/kex#1618).
        const bool offered = module.compiledApart || (asFunction && module.automaticImport);
        if (!offered || m_localModules.contains(moduleName) ||
            !moduleMemberImported(moduleName, name, /*bare=*/!asFunction)) {
            continue;
        }
        if (auto functions = module.exports.find(name); functions != module.exports.end()) {
            for (const auto& function : functions->second) {
                if (!asFunction || !function.signature.params.empty()) {
                    result.push_back(&function);
                }
            }
        }
    }
    return result;
}

auto TypeChecker::importedFunctionVisible(
    const ImportedFunction& function, bool throughReceiver, const TypePtr& receiver) const -> bool {
    // A constructor is never a receiver function: reached bare or not at all.
    if (function.isConstructor && !function.isReceiverFunction &&
        topLevelTypeScoped(function.sourceModule, function.constructorOwner)) {
        return false;
    }
    if (function.sourceModule.empty() || function.visibleByReceiver) {
        return true;
    }
    if (m_importedInterfaces) {
        if (auto module = m_importedInterfaces->modules.find(function.sourceModule);
            module != m_importedInterfaces->modules.end() && module->second.automaticImport) {
            return true;
        }
    }
    // A `make` of a module for a type it does not declare (Blankable's `make
    // String`): reached wherever a `using` brings that module in, as its
    // provider is at run time.
    if (function.isReceiverFunction && function.foreignTarget && throughReceiver &&
        makeModuleVisible(function.sourceModule)) {
        return true;
    }
    // A value of a type declared inside that module (`Date.Weekday.Weekday`
    // for Date's `make Weekday`) carries those functions with it.
    if (function.isReceiverFunction && throughReceiver && receiver &&
        !function.sourceModule.empty() && !function.signature.params.empty()) {
        const auto* actual = std::get_if<NamedType>(&resolve(receiver)->kind);
        const auto* declared = std::get_if<NamedType>(&function.signature.params.front()->kind);
        // Declared through an alias of a module's type of its own name
        // (`make Weekday` for `type Weekday = Weekday.Weekday`), too.
        const auto selfAliased = [&](const std::string& name) {
            const auto last = name.substr(name.rfind('.') + 1);
            return actual->name == name + "." + last ||
                   actual->name.ends_with("." + last + "." + last);
        };
        if (actual && declared && actual->name.starts_with(function.sourceModule + ".") &&
            (namedTypesMatch(actual->name, declared->name) || selfAliased(declared->name))) {
            return true;
        }
    }
    // `sourceName` on a receiver function is the FUNCTION's own name (`close`,
    // set by `addReceiverSig` in prelude_interfaces.hxx) — but `only:`/
    // `except:` on a `using` name the DECLARING TYPE (`using
    // Net.HTTP.WebSocket, only: [Connection]`), not the function. Gating a
    // dot-call candidate on the function's own name checked "close" against
    // ["Connection"] and always lost, so a same-named, same-shaped function on
    // some OTHER, always-visible type (`FileHandle`'s own nullary `close`)
    // was the only candidate left standing — silently wrong overload
    // resolution rather than a missing-import error (kexhq/kex#383). Try the
    // receiver's own type name first; fall back to the function-name check,
    // which is still right for a bare `only: [someFunction]` import of an
    // ordinary module-level export.
    if (function.isReceiverFunction && !function.signature.params.empty()) {
        auto* named = std::get_if<NamedType>(&function.signature.params.front()->kind);
        const auto* declared = named;
        // A function of `make Server<X>` belongs to `X` as much as one of
        // `make X` does: `using Net.HTTP, only: [Client]` brings in
        // `client.get` on its `Server<Client>`.
        if (named && named->name == kex::names::kServerType && named->typeArgs.size() == 1) {
            if (auto* state = std::get_if<NamedType>(&named->typeArgs.front()->kind)) {
                named = state;
            }
        }
        if (named) {
            // A qualified receiver carries access to its own companion's
            // functions, even when obtained without a using declaration.
            if (throughReceiver && named->name == function.sourceModule) {
                return true;
            }
            // A value of a type its module declares (not foreignTarget) reaches
            // that type's `make` functions, as checked: the receiver's type
            // is the one the function was declared for (`URI.URI`).
            if (throughReceiver && receiver && function.isReceiverFunction &&
                !function.foreignTarget) {
                const auto* actual = std::get_if<NamedType>(&resolve(receiver)->kind);
                // A `Server<X>` reaches `make Server<X>` by its `X`.
                if (actual && declared != named && actual->name == declared->name &&
                    actual->typeArgs.size() == 1) {
                    actual = std::get_if<NamedType>(&resolve(actual->typeArgs.front())->kind);
                }
                if (actual && actual->name == named->name) {
                    return true;
                }
            }
            const auto dot = named->name.rfind('.');
            const auto bare = dot == std::string::npos ? named->name : named->name.substr(dot + 1);
            if (moduleMemberImported(function.sourceModule, bare)) {
                return true;
            }
        }
    }
    // Named bare, it is a bare name: a function of a module nested in the one
    // a `using` brings in (`Culture.Culture.of` under `using Culture`) is
    // reached through that module, `Culture.of`, never as `of`.
    return moduleMemberImported(function.sourceModule, function.sourceName, !throughReceiver);
}

auto TypeChecker::moduleMemberImported(
    const std::string& module, const std::string& member, bool bare) const -> bool {
    // A constructor comes in with its type: `using M, only: [Claim]` brings
    // `Claim`'s constructors in too, and `except: [Claim]` leaves them out.
    std::string owningType;
    if (const auto constructors = m_moduleConstructors.find(module);
        constructors != m_moduleConstructors.end()) {
        if (const auto constructor = constructors->second.find(member);
            constructor != constructors->second.end()) {
            const auto& type = constructor->second.typeName;
            owningType = type.substr(type.rfind('.') + 1);
        }
    }
    const auto lists = [&](const std::vector<std::string>& names, const std::string& name) {
        return std::find(names.begin(), names.end(), name) != names.end() ||
               (name == member && !owningType.empty() &&
                std::find(names.begin(), names.end(), owningType) != names.end());
    };
    auto selected = [&](const ImportSelection& import) {
        if (bare && !resolve_core::usingImportsNames(import.alias, import.onlyNames)) {
            return false;
        }
        const bool prefixMatch =
            module == import.module || module.rfind(import.module + ".", 0) == 0;
        // A module nested in the one brought in is one of its names
        // (`Path` under `using FS`), reached by it: its members are not
        // bare names (`separator`), which the checker and BEAM took and
        // the walker refused (`make fuzz-lsp`).
        if (bare && prefixMatch && module != import.module) {
            return false;
        }
        // A `using` brings a constructor in bare, so one of a nested module
        // is not brought in by a `using` of the parent, and one of a type
        // named like its module (`module Permission do type Permission =
        // Readable | ... end`) by no `using` at all: it is always written
        // `Permission.Readable`.
        if (!owningType.empty() &&
            ((prefixMatch && module != import.module) || typeScopedModule(module, owningType))) {
            return false;
        }
        if (!prefixMatch) {
            // A `make X<A> do ... end` sitting directly in a file-header
            // module (`module Data`) attributes its receivers to the
            // record's own qualified name (`Data.UnorderedSet`) — a SIBLING
            // of another type declared in the same file (`Data.Set`), not
            // its ancestor or descendant. `using Data.Set` is meant to bring
            // every flavour the file declares along with it (the header
            // comment says so), so a shared immediate parent is visibility
            // too, not just a literal prefix match (kexhq/kex#229).
            const auto parentOf = [](const std::string& qualified) {
                const auto dot = qualified.rfind('.');
                return dot == std::string::npos ? std::string() : qualified.substr(0, dot);
            };
            const auto importParent = parentOf(import.module);
            if (importParent.empty() || importParent != parentOf(module)) {
                return false;
            }
            // This sibling rule is for type companions, not unrelated
            // modules such as Units.SI and Units.Data.
            if (!m_importedInterfaces || !m_importedInterfaces->typeNames.contains(import.module) ||
                !m_importedInterfaces->typeNames.contains(module)) {
                return false;
            }
        }
        auto selectedMember = member;
        if (prefixMatch && module.size() > import.module.size()) {
            const auto rest = module.substr(import.module.size() + 1);
            const auto dot = rest.find('.');
            selectedMember = rest.substr(0, dot);
        }
        if (!import.onlyNames.empty() && !lists(import.onlyNames, selectedMember)) {
            return false;
        }
        return !lists(import.exceptNames, selectedMember);
    };
    if (std::any_of(m_declarationImports.begin(), m_declarationImports.end(), selected)) {
        return true;
    }
    for (const auto& scope : m_importScopeStack) {
        if (std::any_of(scope.begin(), scope.end(), selected)) {
            return true;
        }
    }
    return false;
}

auto TypeChecker::pushScope() -> void {
    m_scopeStack.emplace_back();
    m_importScopeStack.emplace_back();
}

auto TypeChecker::popScope() -> void {
    if (!m_scopeStack.empty()) {
        m_scopeStack.pop_back();
        m_importScopeStack.pop_back();
    }
}

auto TypeChecker::defineVar(const std::string& name, TypePtr type, TypeEnv::Binding binding)
    -> void {
    auto& env = m_scopeStack.empty() ? m_globals : m_scopeStack.back();
    env.set(name, std::move(type), binding);
}

auto TypeChecker::declareVar(
    const std::string& name,
    TypePtr type,
    bool isVar,
    SourceLocation where,
    SourceLocation named,
    std::optional<ConstantNumber> constant,
    bool calledBare) -> void {
    if (named.line == 0) {
        named = where;
    }
    const auto& env = m_scopeStack.empty() ? m_globals : m_scopeStack.back();
    if (const auto* existing = env.binding(name); existing && !existing->implicit) {
        const auto first = *existing;
        error(
            !first.isVar ? diag::Code::RedeclareImmutable
            : isVar      ? diag::Code::RedeclareVarAgain
                         : diag::Code::RedeclareVarAsLet,
            where, {{"name", name}});
        defineVar(name, std::move(type), first);
        return;
    }
    defineVar(
        name, std::move(type), {isVar, false, named.line, named.column, constant, calledBare});
    if (m_recordsNames) {
        m_bindingSites.emplace_back(name, named);
    }
}

auto TypeChecker::lookupVar(const std::string& name) const -> TypePtr {
    for (auto it = m_scopeStack.rbegin(); it != m_scopeStack.rend(); ++it) {
        if (auto type = it->get(name)) {
            return emptyVarAsKnown(type);
        }
    }
    return emptyVarAsKnown(m_globals.get(name));
}

auto TypeChecker::emptyVarAsKnown(const TypePtr& type) const -> TypePtr {
    if (!type || m_emptyVarHoles.empty()) {
        return type;
    }
    const bool held = anyType(
        type,
        [&](const TypePtr& part) {
            const auto* var = std::get_if<TypeVar>(&part->kind);
            return var && m_emptyVarHoles.contains(var->id);
        },
        NullType::Unknown);
    return held ? resolvedThroughout(type) : type;
}

auto TypeChecker::bindingOf(const std::string& name) const -> const TypeEnv::Binding* {
    for (auto it = m_scopeStack.rbegin(); it != m_scopeStack.rend(); ++it) {
        if (const auto* binding = it->binding(name)) {
            return binding;
        }
    }
    return m_globals.binding(name);
}

auto TypeChecker::bindingScope(const std::string& name) const -> std::optional<std::size_t> {
    for (auto i = m_scopeStack.size(); i > 0; --i) {
        if (m_scopeStack[i - 1].binding(name)) {
            return i - 1;
        }
    }
    return std::nullopt;
}

// Called right after the block's own scope is pushed: its parameters, and
// what it binds, live there and above.
auto TypeChecker::enterBlock(const ast::Lambda& block) -> BlockFrameGuard {
    std::vector<std::pair<std::string, SourceLocation>> names;
    for (const auto& param : block.params) {
        names.emplace_back(param.name, param.location);
    }
    refuseRepeatedParameters(names);
    m_blockFrames.push_back({m_scopeStack.size() - 1, m_threadedBlocks.contains(&block)});
    return BlockFrameGuard{m_blockFrames};
}

// A block captures values, so an assignment in it to a `var` of the code
// around it changes only its own copy. Both backends carry the change back
// out for a block passed straight to a call, positionally or as the trailing
// block, somewhere in the operands of a statement that is a call, a `let` or
// `var` of a single name, or an assignment: the statement runs the call with
// the variables threaded through (ir::Lowering::lowerThreadedStatement).
// These are those blocks.
auto TypeChecker::markThreadedBlocks(const ast::Expr& statement) -> void {
    const ast::Expr* source = nullptr;
    if (const auto* let = std::get_if<ast::LetExpr>(&statement.kind)) {
        if (let->pattern && std::holds_alternative<ast::VarPattern>(let->pattern->kind)) {
            source = let->value.get();
        }
    } else if (const auto* var = std::get_if<ast::VarExpr>(&statement.kind)) {
        if (var->pattern && std::holds_alternative<ast::VarPattern>(var->pattern->kind)) {
            source = var->value.get();
        }
    } else if (const auto* assign = std::get_if<ast::AssignExpr>(&statement.kind)) {
        source = assign->value.get();
    } else if (
        std::holds_alternative<ast::DotCall>(statement.kind) ||
        std::holds_alternative<ast::FunctionCall>(statement.kind)) {
        source = &statement;
    }
    if (!source) {
        return;
    }
    const auto passed = [&](const ast::ExprPtr& argument) {
        const auto* block = argument ? std::get_if<ast::Lambda>(&argument->kind) : nullptr;
        if (block && !block->collection) {
            m_threadedBlocks.insert(block);
        }
    };
    std::function<void(const ast::Expr&)> visit = [&](const ast::Expr& expr) {
        if (const auto* call = std::get_if<ast::DotCall>(&expr.kind)) {
            for (const auto& argument : call->args) {
                passed(argument);
            }
            if (call->block) {
                passed(*call->block);
            }
        } else if (const auto* call = std::get_if<ast::FunctionCall>(&expr.kind)) {
            for (const auto& argument : call->args) {
                passed(argument);
            }
            if (call->block) {
                passed(*call->block);
            }
        }
        ast::forEachOperand(expr, [&](const ast::ExprPtr& operand) {
            if (operand) {
                visit(*operand);
            }
        });
    };
    visit(*source);
}

auto TypeChecker::checkCapturedAssignment(const ast::Expr& assignment, const std::string& name)
    -> void {
    const auto scope = bindingScope(name);
    if (!scope) {
        return;
    }
    // Every block between the assignment and the variable must carry it out.
    for (auto frame = m_blockFrames.rbegin();
         frame != m_blockFrames.rend() && frame->scope > *scope; ++frame) {
        if (!frame->threaded) {
            error(diag::Code::CapturedVarAssignmentLost, assignment.location, {{"name", name}});
            return;
        }
    }
}

// The declared result of a zero-parameter binding named `name` — what a bare
// reference to it evaluates to, since naming one auto-calls it. Only a single,
// fully concrete signature answers: a generic result (`A`, a type variable)
// would need instantiating per use, which the call path does and this doesn't.
auto TypeChecker::zeroParameterSignature(const std::string& name) const -> const Signature* {
    const std::vector<Signature>* signatures = nullptr;
    if (auto scoped = m_scopedDeclaredSignatures.find(m_currentModulePath + "\n" + name);
        scoped != m_scopedDeclaredSignatures.end()) {
        signatures = &scoped->second;
    } else if (auto user = m_userSignatures.find(name); user != m_userSignatures.end()) {
        signatures = &user->second;
    }
    if (!signatures || signatures->size() != 1 || !signatures->front().params.empty()) {
        return nullptr;
    }
    return &signatures->front();
}

auto TypeChecker::zeroArgBindingResult(const std::string& name) -> TypePtr {
    const auto* signature = zeroParameterSignature(name);
    if (!signature || !signature->result) {
        return nullptr;
    }
    auto result = resolve(signature->result);
    std::function<bool(const TypePtr&)> mentionsTypeParameter = [&](const TypePtr& type) -> bool {
        if (!type) {
            return true;
        }
        const auto resolved = resolve(type);
        if (const auto* named = std::get_if<NamedType>(&resolved->kind)) {
            if (named->name.size() == 1 && kex::startsUppercase(named->name)) {
                return true;
            }
            return std::any_of(
                named->typeArgs.begin(), named->typeArgs.end(), mentionsTypeParameter);
        }
        if (const auto* list = std::get_if<ListType>(&resolved->kind)) {
            return mentionsTypeParameter(list->element);
        }
        if (const auto* optional = std::get_if<OptionalType>(&resolved->kind)) {
            return mentionsTypeParameter(optional->inner);
        }
        if (const auto* map = std::get_if<MapType>(&resolved->kind)) {
            return mentionsTypeParameter(map->key) || mentionsTypeParameter(map->value);
        }
        if (const auto* tuple = std::get_if<TupleType>(&resolved->kind)) {
            return std::any_of(
                tuple->elements.begin(), tuple->elements.end(), mentionsTypeParameter);
        }
        return false;
    };
    if (containsOpenType(result) || mentionsTypeParameter(result)) {
        return nullptr;
    }
    return result;
}

// A bare reference to a function of one or more parameters, used as a VALUE
// rather than called (`check(addPair)`, no `~`) — lowering eta-expands this
// into an actual closure, so the checker must give it a real FuncType
// instead of leaving it Unknown (permissive), which let a function whose
// shape didn't actually match the expected parameter type through to
// misbehave or crash at runtime instead of being rejected here (#350). Only
// a single, fully concrete signature answers — an overloaded name is
// ambiguous without a call's arguments to select by, and a generic
// parameter/result would need instantiating fresh per use, which this
// narrower path does not attempt (mirrors zeroArgBindingResult).
auto TypeChecker::functionValueType(const std::string& name) -> TypePtr {
    auto it = m_userSignatures.find(name);
    if (it == m_userSignatures.end() || it->second.empty()) {
        // A function a `using` brings in, named bare, is that function as
        // one of this program's is: left Unknown, `token.length` under
        // `using Random` checked clean and failed on both backends (found by
        // `make fuzz-metamorphic`). One plain function, not a receiver's.
        auto candidates = importedCandidates(name);
        if (candidates.empty() && m_importedInterfaces) {
            // A module compiled apart, its names brought in bare by a `using`.
            for (const auto& [moduleName, module] : m_importedInterfaces->modules) {
                if (!module.compiledApart || !moduleMemberImported(moduleName, name, true)) {
                    continue;
                }
                if (const auto exported = module.exports.find(name);
                    exported != module.exports.end()) {
                    for (const auto& function : exported->second) {
                        candidates.push_back(&function);
                    }
                }
            }
        }
        const auto* only = candidates.size() == 1 ? candidates.front() : nullptr;
        if (!only || only->isReceiverFunction || !only->signature.result ||
            only->signature.params.empty()) {
            return nullptr;
        }
        std::vector<TypePtr> params;
        for (const auto& param : only->signature.params) {
            params.push_back(resolve(param));
        }
        const auto result = resolve(only->signature.result);
        if (containsOpenType(result) ||
            std::any_of(params.begin(), params.end(), [](const TypePtr& p) {
                return containsOpenType(p);
            })) {
            return nullptr;
        }
        return Type::func(std::move(params), result);
    }
    const auto& signature = it->second.front();
    if (signature.params.empty() || !signature.result) {
        return nullptr;
    }
    std::vector<TypePtr> params;
    for (const auto& param : signature.params) {
        params.push_back(resolve(param));
    }
    auto result = resolve(signature.result);
    // The clauses of one function (`area(Circle(r))` beside `area(Square(s))`)
    // take the same parameters: one function of them, answering what every
    // clause does (kexhq/kex#753). Overloads by type stay ambiguous.
    for (auto other = std::next(it->second.begin()); other != it->second.end(); ++other) {
        if (!other->result || other->params.size() != params.size()) {
            return nullptr;
        }
        for (std::size_t i = 0; i < params.size(); ++i) {
            if (!typesEqual(resolve(other->params[i]), params[i])) {
                return nullptr;
            }
        }
        result = joinBranchType(result, resolve(other->result));
        if (!result) {
            return nullptr;
        }
    }
    if (containsOpenType(result) || std::any_of(params.begin(), params.end(), [](const TypePtr& p) {
            return containsOpenType(p);
        })) {
        return nullptr;
    }
    return Type::func(std::move(params), result);
}

namespace {
// An inference variable prints as `T7`: its number in the checker, which
// says nothing to the reader, and changes whenever unrelated code above it
// does. In a message it is renamed to a letter, the way a signature's generic
// parameters are written (`A -> B`), picking letters that message does not
// already use: `expects A -> B, but got Integer? -> T7 -> T7` reads
// `… but got Integer? -> C -> C`. Two mentions of one variable keep one
// letter, which is the information the number carried.
auto nameInferenceVariables(const std::string& message) -> std::string {
    const auto word = [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
    };
    // A variable is `T` and digits, standing alone.
    const auto variableAt = [&](std::size_t i) -> std::size_t {
        if (message[i] != 'T' || (i > 0 && word(message[i - 1]))) {
            return 0;
        }
        std::size_t end = i + 1;
        while (end < message.size() && std::isdigit(static_cast<unsigned char>(message[end]))) {
            ++end;
        }
        if (end == i + 1 || (end < message.size() && word(message[end]))) {
            return 0;
        }
        return end - i;
    };
    std::set<char> taken;
    bool any = false;
    for (std::size_t i = 0; i < message.size(); ++i) {
        if (variableAt(i)) {
            any = true;
        }
        if (std::isupper(static_cast<unsigned char>(message[i])) &&
            (i == 0 || !word(message[i - 1])) &&
            (i + 1 == message.size() || !word(message[i + 1]))) {
            taken.insert(message[i]);
        }
    }
    if (!any) {
        return message;
    }
    std::unordered_map<std::string, std::string> names;
    char next = 'A';
    std::string renamed;
    for (std::size_t i = 0; i < message.size();) {
        const auto length = variableAt(i);
        if (!length) {
            renamed += message[i++];
            continue;
        }
        const auto variable = message.substr(i, length);
        auto name = names.find(variable);
        if (name == names.end()) {
            while (next <= 'Z' && taken.count(next)) {
                ++next;
            }
            // Out of letters: the number is still a name.
            std::string letter = next <= 'Z' ? std::string(1, next++) : variable;
            name = names.emplace(variable, letter).first;
        }
        renamed += name->second;
        i += length;
    }
    return renamed;
}

// The inference variables in a diagnostic's values named across all of
// them, the way nameInferenceVariables names them across one message: the
// same variable gets the same letter in every value, two different ones never
// share a letter. The values are named as one text, joined by a separator no
// type ever prints.
auto nameInferenceVariablesIn(diag::Args& args) -> void {
    constexpr char separator = '\x1f';
    std::string joined;
    for (const auto& [_, value] : args) {
        joined += value;
        joined += separator;
    }
    const auto named = nameInferenceVariables(joined);
    std::size_t start = 0;
    for (auto& [_, value] : args) {
        const auto end = named.find(separator, start);
        value = named.substr(start, end - start);
        start = end + 1;
    }
}
} // namespace

auto TypeChecker::error(diag::Code code, SourceLocation loc, diag::Args args) -> void {
    if (m_diagnostics) {
        nameInferenceVariablesIn(args);
        m_diagnostics->push_back(
            makeDiagnostic(Diagnostic::Level::Error, code, loc, std::move(args)));
    }
}

auto TypeChecker::warning(diag::Code code, SourceLocation loc, diag::Args args) -> void {
    if (m_diagnostics) {
        nameInferenceVariablesIn(args);
        m_diagnostics->push_back(
            makeDiagnostic(Diagnostic::Level::Warning, code, loc, std::move(args)));
    }
}

auto TypeChecker::labelLast(std::string primary, SourceLocation other, std::string otherLabel)
    -> void {
    if (!m_diagnostics || m_diagnostics->empty()) {
        return;
    }
    auto& last = m_diagnostics->back();
    last.label = std::move(primary);
    // Only a place in the diagnostic's own file: a declaration in the standard
    // library or another unit would print that file, which the reader did not
    // write and a spec's expected output cannot name.
    if (other.line > 0 && other.file == last.location.file) {
        last.labels.push_back({other, std::move(otherLabel)});
    }
}

auto TypeChecker::resultExpressionOf(const ast::FunctionClause& clause) -> const ast::Expr* {
    if (clause.body.empty() || !clause.body.back()) {
        return nullptr;
    }
    const ast::Expr* result = clause.body.back().get();
    if (const auto* returned = std::get_if<ast::ReturnExpr>(&result->kind)) {
        result = returned->value.get();
    }
    return result;
}

auto TypeChecker::hasNoValue(const ast::Expr* expr) -> bool {
    if (!expr) {
        return false;
    }
    if (const auto* conditional = std::get_if<ast::IfExpr>(&expr->kind)) {
        return !conditional->elseBody;
    }
    return std::holds_alternative<ast::TrailingIf>(expr->kind);
}

auto TypeChecker::typeMismatch(SourceLocation loc, const TypePtr& expected, const TypePtr& actual)
    -> void {
    if (const auto trait = distinctTraitClash(actual, expected); !trait.empty()) {
        error(
            diag::Code::DistinctAsTraitValue, loc,
            {{"type", typeToString(innermostDistinct(actual))},
             {"trait", trait},
             {"backing", typeToString(distinctBacking(innermostDistinct(actual)))}});
        return;
    }
    diag::Args args = {{"expected", typeToString(expected)}, {"actual", typeToString(actual)}};
    if (const auto* never = std::get_if<NeverType>(&expected->kind);
        never && !never->leftRecord.empty()) {
        args.emplace_back("left", never->leftRecord);
        args.emplace_back("right", never->rightRecord);
        error(diag::Code::TypeMismatchIncompatibleRecords, loc, std::move(args));
        return;
    }
    error(diag::Code::TypeMismatch, loc, std::move(args));
}

} // namespace kex::semantic

namespace kex::semantic {

auto TypeChecker::constantType(const std::string& name) const -> TypePtr {
    // A constant of a module is a bare name inside it and under a `using` of
    // it: `Hour` was typed as `TimeUnit.Hour` anywhere, and then was no name
    // the walker knew and the atom `:Hour` on BEAM.
    const auto inReach = [&](const std::string& module) {
        return module.empty() || withinModule(module) || moduleMemberImported(module, name, true);
    };
    for (auto scope = m_currentModulePath;;) {
        if (const auto found = m_userSignatures.find(kex::mangle::qualify(scope, name));
            found != m_userSignatures.end()) {
            for (const auto& signature : found->second) {
                if (signature.params.empty() &&
                    (!scope.empty() || inReach(signature.declaringModule))) {
                    return signature.result;
                }
            }
        }
        if (scope.empty()) {
            break;
        }
        const auto dot = scope.rfind('.');
        scope.resize(dot == std::string::npos ? 0 : dot);
    }
    // One a `using` imports from a unit compiled apart (`STATUSES`).
    if (m_importedInterfaces) {
        for (const auto& [_, module] : m_importedInterfaces->modules) {
            if (const auto exports = module.exports.find(name); exports != module.exports.end()) {
                for (const auto& function : exports->second) {
                    if (!function.isConstructor && function.signature.params.empty() &&
                        inReach(function.sourceModule)) {
                        return function.signature.result;
                    }
                }
            }
        }
    }
    return nullptr;
}

} // namespace kex::semantic

namespace kex::semantic {

auto TypeChecker::constructorArityInScope(const std::string& name) -> std::optional<size_t> {
    for (const auto& [module, constructors] : m_moduleConstructors) {
        if (const auto constructor = constructors.find(name);
            constructor != constructors.end() &&
            (withinModule(module) || moduleMemberImported(module, name))) {
            return constructor->second.arity;
        }
    }
    if (m_adtOfConstructor.contains(name)) {
        if (const auto arity = m_constructorArity.find(name); arity != m_constructorArity.end()) {
            return arity->second;
        }
    }
    return std::nullopt;
}

auto TypeChecker::importedTypeOverPrelude(const std::string& name) const -> TypePtr {
    const bool preludeConstructor =
        m_importedInterfaces &&
        std::any_of(
            m_importedInterfaces->adts.begin(), m_importedInterfaces->adts.end(),
            [&](const ImportedADT& adt) {
                return adt.module.empty() &&
                       std::find(adt.constructors.begin(), adt.constructors.end(), name) !=
                           adt.constructors.end();
            });
    if (!preludeConstructor) {
        return nullptr;
    }
    if (const auto declared = m_constructorResult.find(name);
        declared != m_constructorResult.end() && declared->second.declaredHere) {
        return nullptr;
    }
    for (const auto& [module, constructors] : m_moduleConstructors) {
        if (constructors.contains(name) &&
            (withinModule(module) || moduleMemberImported(module, name))) {
            return nullptr;
        }
    }
    const auto suffix = "." + name;
    const auto inScope = [&](const std::string& qualified) {
        if (!qualified.ends_with(suffix) || qualified.starts_with("<prelude>")) {
            return false;
        }
        const auto module = qualified.substr(0, qualified.size() - suffix.size());
        return withinModule(module) || moduleMemberImported(module, name);
    };
    for (const auto& [qualified, _] : m_recordFields) {
        if (inScope(qualified)) {
            return Type::named(qualified);
        }
    }
    if (m_importedInterfaces) {
        for (const auto& [qualified, _] : m_importedInterfaces->recordFields) {
            if (inScope(qualified)) {
                return Type::named(qualified);
            }
        }
    }
    return nullptr;
}

auto TypeChecker::nullaryConstructorType(const std::string& name) -> TypePtr {
    if (auto constructed = constructorResultType(name, {});
        constructed && m_nullaryConstructors.contains(name)) {
        return constructed;
    }
    // A nullary constructor's value is that variant of the ADT declaring it
    // (NamedType::variant), found through the declaration the name means here:
    // one this program declares at top level, else one its module or a `using`
    // brings in, else a top-level one of an imported unit (the prelude's
    // `MessageError.Timeout` gives way to `using Net`'s `Timeout`).
    const auto topLevel = [&]() -> TypePtr {
        if (!m_nullaryConstructors.contains(name)) {
            return nullptr;
        }
        const auto adt = m_adtOfConstructor.find(name);
        return adt == m_adtOfConstructor.end() ? nullptr : Type::variantOf(adt->second, name);
    };
    if (const auto declared = m_constructorResult.find(name);
        declared != m_constructorResult.end() && declared->second.declaredHere) {
        if (auto type = topLevel()) {
            return type;
        }
    }
    for (const auto& [module, constructors] : m_moduleConstructors) {
        auto constructor = constructors.find(name);
        if (constructor == constructors.end() || constructor->second.arity != 0 ||
            constructor->second.typeName.empty()) {
            continue;
        }
        if (topLevelTypeScoped(module, constructor->second.typeName)) {
            continue;
        }
        // Inside its own module the constructor is in scope as written: `Name`
        // in `module App.Models.User` is its `UserDetail.Name`, not a
        // same-named record elsewhere (`Net.DNS.Name`).
        if (withinModule(module) || moduleMemberImported(module, name)) {
            return Type::variantOf(constructor->second.typeName, name);
        }
    }
    if (auto type = topLevel()) {
        return type;
    }
    if (m_importedInterfaces) {
        for (const auto& [_, module] : m_importedInterfaces->modules) {
            if (auto exports = module.exports.find(name); exports != module.exports.end()) {
                for (const auto& function : exports->second) {
                    if (function.isConstructor && function.signature.params.empty() &&
                        importedFunctionVisible(function)) {
                        return variantType(function.signature.result, name);
                    }
                }
            }
        }
    }
    // A spelling two ADTs share: the one in scope.
    if (const auto* owner = scopedConstructorOwner(name);
        owner && owner->arity == 0 && !owner->generic) {
        return Type::variantOf(owner->adt, name);
    }
    return nullptr;
}

// The variant `name` of the ADT a constructor's declared result is, or that
// result as declared when it is not a plain ADT.
auto TypeChecker::variantType(const TypePtr& result, const std::string& name) const -> TypePtr {
    const auto* adt = std::get_if<NamedType>(&resolve(result)->kind);
    return adt && adt->typeArgs.empty() && adt->variant.empty() ? Type::variantOf(adt->name, name)
                                                                : result;
}

} // namespace kex::semantic

namespace kex::semantic {

// Whether `function`'s receiver is the type of the `make` block being checked.
auto TypeChecker::takesThis(const Signature& function) -> bool {
    if (!m_currentMakeType || function.params.empty()) {
        return false;
    }
    const auto receiver = resolve(function.params.front());
    const auto made = resolve(m_currentMakeType);
    const auto* own = std::get_if<NamedType>(&receiver->kind);
    const auto* wanted = std::get_if<NamedType>(&made->kind);
    if (wanted && own) {
        return ownTypeIdentity(own->name) == ownTypeIdentity(wanted->name);
    }
    return typesEqual(receiver, made);
}

// The arguments `name` needs beside `this`, as a function of the type whose
// `make` block is being checked; none when that type has no such function.
auto TypeChecker::ownFunctionArguments(const std::string& name) -> std::optional<BareArity> {
    BareArity arity;
    if (const auto functions = m_receiverSignatures.find(name);
        m_inMakeBlock && functions != m_receiverSignatures.end()) {
        for (const auto& function : functions->second) {
            if (takesThis(function)) {
                const auto required = function.requiredParams.value_or(function.params.size());
                arity.add(required > 0 ? required - 1 : 0, function.params.size() - 1);
            }
        }
    }
    return arity.reached();
}

// Inside a `make` block, `name` with `argTypes` as a function of the block's
// own type called on `this` (`decorate(@name)`, or `seed` named bare): one
// such function takes `this` and those arguments. Decided as the type's own;
// null when none does.
auto TypeChecker::ownFunctionOnThis(
    const ast::Expr& expr, const std::string& name, const std::vector<TypePtr>& argTypes)
    -> TypePtr {
    if (!m_inMakeBlock || !m_currentMakeType) {
        return nullptr;
    }
    // In a trait's default, a requirement named bare is called on `this`, as
    // `this.label` is: `let shout = label.upperCase`. It was found only when
    // some type already implemented the trait; otherwise it was reported as an
    // undefined name, whatever else the default got wrong (the plan's §11,
    // item 9). Typed by the requirement; lowering emits the default per
    // claiming type, as before.
    if (m_currentTrait && isThisPlaceholder(resolve(m_currentMakeType))) {
        for (const auto& required : m_currentTrait->requiredFunctions) {
            if (required.name == name && required.params.size() == argTypes.size()) {
                // Lowered as `name(this)` in each claiming type's copy of the
                // default: a bare `label` was lowered as a variable on BEAM
                // ("unbound variable 'Label'").
                DecidedCall own{CallKind::MakeFunction, typeToString(m_currentMakeType)};
                own.onThis = true;
                m_decidedCalls[&expr] = std::move(own);
                return required.result ? required.result : Type::unknown();
            }
        }
    }
    const auto functions = m_receiverSignatures.find(name);
    if (functions == m_receiverSignatures.end()) {
        return nullptr;
    }
    // `this` and the arguments, with any trailing defaulted parameters left
    // for their defaults: `tick()` for `tick(by: Integer = 1)` (kexhq/kex#790).
    const auto given = argTypes.size() + 1;
    const bool fits = std::any_of(
        functions->second.begin(), functions->second.end(), [&](const Signature& function) {
            const auto required = function.requiredParams.value_or(function.params.size());
            return given >= required && given <= function.params.size() && takesThis(function);
        });
    if (!fits) {
        return nullptr;
    }
    std::vector<TypePtr> withThis{m_currentMakeType};
    withThis.insert(withThis.end(), argTypes.begin(), argTypes.end());
    auto result = checkCall(name, withThis, expr.location, true, nullptr, &expr);
    // Whatever the call itself decided, this is what it is.
    DecidedCall own{CallKind::MakeFunction, typeToString(m_currentMakeType)};
    own.onThis = true;
    m_decidedCalls[&expr] = std::move(own);
    return result;
}

// Inside a `make` block, whether `name` is one of the functions the block's
// own type defines (any block for it), all of which are known before any
// body is checked (noteOwnFunctions).
auto TypeChecker::ownFunctionOfMake(const std::string& name) const -> bool {
    if (!m_inMakeBlock || !m_currentMakeType) {
        return false;
    }
    const auto own = m_ownFunctionsByTarget.find(ownTargetKey(m_currentMakeType));
    if (own == m_ownFunctionsByTarget.end()) {
        return false;
    }
    const auto prefix = name + "/";
    const auto at = own->second.lower_bound(prefix);
    return at != own->second.end() && at->starts_with(prefix);
}

auto TypeChecker::ownFreeFunction(const Signature& signature) const -> bool {
    return signature.declaringModule == m_currentModulePath ||
           (!signature.declaringModule.empty() && withinModule(signature.declaringModule));
}

// A function of this module, or of the `make` block being checked, hides an
// imported one of its name, whatever each takes. A bare call only the imported
// one fits was accepted here and failed in the build (kexhq/kex#1462).
auto TypeChecker::reportHiddenImport(
    const ast::Expr& expr, const ast::FunctionCall& call, const std::vector<TypePtr>& argTypes)
    -> bool {
    const auto& name = call.name;
    if (kex::mangle::hasScope(name) || lookupVar(name)) {
        return false;
    }
    // Whether `signature` takes the arguments, the first `skipped` of its
    // parameters given by the call itself (`this`).
    const auto takes = [&](const Signature& signature, std::size_t skipped) {
        const auto required = signature.requiredParams.value_or(signature.params.size());
        if (argTypes.size() + skipped < required ||
            argTypes.size() + skipped > signature.params.size()) {
            return false;
        }
        // Named arguments are not in the order of the parameters.
        for (std::size_t i = 0; call.namedArgs.empty() && i < argTypes.size(); ++i) {
            if (!argMatchesParam(resolve(argTypes[i]), signature.params[i + skipped])) {
                return false;
            }
        }
        return true;
    };
    const Signature* own = nullptr;
    if (ownFunctionOfMake(name)) {
        for (const auto& function : m_receiverSignatures[name]) {
            if (function.makeModule != m_currentMakeModule || function.params.empty() ||
                !argMatchesParam(resolve(m_currentMakeType), function.params.front())) {
                continue;
            }
            // On `this`, or on its first argument.
            if (takes(function, 1) || takes(function, 0)) {
                return false;
            }
            own = own ? own : &function;
        }
    }
    std::vector<std::pair<std::string, const Signature*>> imported;
    for (const auto& [key, signatures] : m_userSignatures) {
        if (kex::mangle::memberOf(key) != name) {
            continue;
        }
        for (const auto& signature : signatures) {
            if (ownFreeFunction(signature)) {
                // One without parameters may hold a function, which is called.
                if (signature.params.empty() || takes(signature, 0)) {
                    return false;
                }
                own = own ? own : &signature;
            } else if (
                !signature.declaringModule.empty() &&
                freeFunctionVisible(signature.declaringModule, name)) {
                imported.emplace_back(signature.declaringModule, &signature);
            }
        }
    }
    if (!own) {
        return false;
    }
    for (const auto* function : usingImportedFunctions(name, false)) {
        imported.emplace_back(function->sourceModule, &function->signature);
    }
    std::set<std::string> fitting;
    for (const auto& [module, signature] : imported) {
        if (takes(*signature, 0)) {
            fitting.insert(module);
        }
    }
    if (fitting.empty()) {
        return false;
    }
    error(
        diag::Code::OwnFunctionHidesImported, expr.location,
        {{"owner", m_currentModulePath.empty() ? "program" : "module"},
         {"signature", displaySignature(name, *own)},
         {"function", kex::mangle::qualify(*fitting.begin(), name)}});
    return true;
}

// A bare call that only `make` functions answer is a dot call, as both
// backends run it (lowering's FunctionCall cascade): inside a make block,
// written one argument short of the block's own function, `this` is the
// receiver (`decorate(@name)`, kexhq/kex#281); otherwise the first argument
// is (`shout(tag)`, UFCS). A binding of the name, or a function at the
// written arity, still answers it instead. Null when neither applies.
auto TypeChecker::bareDotCall(
    const ast::Expr& expr, const ast::FunctionCall& call, const std::vector<TypePtr>& argTypes)
    -> TypePtr {
    const auto& name = call.name;
    if (kex::mangle::hasScope(name) || lookupVar(name)) {
        return nullptr;
    }
    const auto functions = m_receiverSignatures.find(name);
    if (functions == m_receiverSignatures.end()) {
        return nullptr;
    }
    const auto suffix = std::string(kex::mangle::kSeparator) + name;
    for (const auto& [key, signatures] : m_userSignatures) {
        if (key == name || key.ends_with(suffix)) {
            for (const auto& signature : signatures) {
                // The block's own function comes before an imported one.
                if (signature.params.size() == argTypes.size() &&
                    (!ownFunctionOfMake(name) || ownFreeFunction(signature))) {
                    return nullptr;
                }
            }
        }
    }
    // A function of `arity` parameters, receiver included; of `receiver`'s
    // type when one is given.
    const auto functionAt = [&](std::size_t arity, const TypePtr& receiver) {
        const auto* wanted = receiver ? std::get_if<NamedType>(&resolve(receiver)->kind) : nullptr;
        return std::any_of(
            functions->second.begin(), functions->second.end(), [&](const Signature& function) {
                if (function.params.size() != arity) {
                    return false;
                }
                if (!receiver) {
                    return true;
                }
                const auto* own = std::get_if<NamedType>(&resolve(function.params.front())->kind);
                if (wanted && own) {
                    return ownTypeIdentity(own->name) == ownTypeIdentity(wanted->name);
                }
                return typesEqual(resolve(function.params.front()), resolve(receiver));
            });
    };
    if (auto own = ownFunctionOnThis(expr, name, argTypes)) {
        return own;
    }
    // One of the block's own functions, called with arguments no form of it
    // takes: not on `this` (`countdown()` for `countdown(k)`), nor through a
    // first argument it could be called on. Every function of a block is
    // registered before any body is checked, so the count is provably wrong.
    if (ownFunctionOfMake(name)) {
        const bool throughFirst =
            !argTypes.empty() &&
            (functionAt(argTypes.size(), argTypes.front()) ||
             (isUndetermined(resolve(argTypes.front())) && functionAt(argTypes.size(), nullptr)));
        if (!throughFirst) {
            std::set<std::size_t> arities;
            for (const auto& function : functions->second) {
                if (!function.params.empty() &&
                    functionAt(function.params.size(), m_currentMakeType)) {
                    arities.insert(function.params.size() - 1);
                }
            }
            std::string expected;
            for (const auto arity : arities) {
                expected += (expected.empty() ? "" : ", ") + std::to_string(arity);
            }
            error(
                arities.size() > 1 ? diag::Code::FunctionArityChoice : diag::Code::FunctionArity,
                expr.location,
                {{"name", name}, {"count", expected}, {"given", std::to_string(argTypes.size())}});
            return Type::unknown();
        }
    }
    if (argTypes.empty() || !functionAt(argTypes.size(), nullptr)) {
        return nullptr;
    }
    auto result = checkCall(name, argTypes, expr.location, true, nullptr, &expr);
    if (!m_decidedCalls.contains(&expr)) {
        const auto receiver = resolve(argTypes.front());
        if (const auto own = ownTypeAnswers(argTypes, name)) {
            m_decidedCalls[&expr] = own->decision();
        } else if (isUndetermined(receiver)) {
            decideDispatch(&expr, name);
        }
    }
    return result;
}

} // namespace kex::semantic

namespace kex::semantic {

auto TypeChecker::decideDispatch(const ast::Expr* callExpr, const std::string& name) -> void {
    m_decidedCalls[callExpr] = {CallKind::Dispatch, name};
    // One imported module answering it, as this scope sees the providers:
    // its dispatcher is the target, and lowering calls it rather than
    // searching the providers itself.
    const auto* call = std::get_if<ast::DotCall>(&callExpr->kind);
    if (!m_importedInterfaces || !m_linkedModules || !call || !call->receiver ||
        m_resolvedCalls.contains(call)) {
        return;
    }
    if (auto choice = importedFunctionChoice(*call, name)) {
        m_resolvedCalls[call] = std::move(*choice);
        return;
    }
    // A function of this program by that name, in a `make` block or a module,
    // competes with the import at run time: that stays the value's to decide.
    // A higher-kinded trait's requirement registered under the name (`map`
    // on any `F<A>`, §8.2) is no definition of this program.
    const auto definedHere = [&] {
        const auto functions = m_receiverSignatures.find(name);
        return functions != m_receiverSignatures.end() &&
               std::any_of(
                   functions->second.begin(), functions->second.end(), [](const Signature& s) {
                       return s.params.empty() || !s.params[0] ||
                              !std::holds_alternative<TypeApp>(s.params[0]->kind);
                   });
    }();
    if (definedHere || m_userSignatures.contains(name)) {
        return;
    }
    const auto providers = m_importedInterfaces->receiverFunctions.find(name);
    if (providers == m_importedInterfaces->receiverFunctions.end()) {
        return;
    }
    const int arity =
        static_cast<int>(call->args.size() + call->namedArgs.size()) + 1 + (call->block ? 1 : 0);
    // Each module providing it at this arity that is in scope here: a
    // `make` for a type its module does not declare is reached only through
    // a `using` of that module, as lowering filters it.
    std::map<std::string, std::vector<const ImportedFunction*>> byModule;
    for (const auto& candidate : providers->second) {
        if (candidate.backendArity != arity) {
            continue;
        }
        // A module this build does not link provides nothing at run time.
        if (!m_linkedModules->contains(candidate.backendModule)) {
            continue;
        }
        // Nor does one declared for an alias: no value has that type.
        if (candidate.aliasReceiver) {
            continue;
        }
        if (candidate.foreignTarget && !makeModuleVisible(candidate.sourceModule)) {
            continue;
        }
        byModule[candidate.backendModule].push_back(&candidate);
    }
    // A module's dispatcher: the provider under the call's own name.
    const auto dispatcherOf = [&](const std::string& module) -> const ImportedFunction* {
        const auto found = byModule.find(module);
        if (found == byModule.end()) {
            return nullptr;
        }
        for (const auto* candidate : found->second) {
            if (candidate->backendFunction == name) {
                return candidate;
            }
        }
        return nullptr;
    };
    if (byModule.size() == 1) {
        if (const auto* dispatcher = dispatcherOf(byModule.begin()->first)) {
            m_resolvedCalls[call] = dispatcherTarget(*dispatcher);
        }
        return;
    }
    // Several: the prelude's dispatcher for every value the others' providers
    // do not take, each of those chosen by the value — by its type, where
    // that is a record or a primitive a guard can test, or by its registered
    // owner, where the module's provider is a dispatcher for any receiver.
    const auto* prelude = dispatcherOf(names::kPreludeModule);
    if (!prelude || !call->namedArgs.empty()) {
        return;
    }
    std::vector<RuntimeAlternative> alternatives;
    for (const auto& [module, candidates] : byModule) {
        if (module == names::kPreludeModule) {
            continue;
        }
        std::vector<RuntimeAlternative> typed;
        bool generic = false;
        for (const auto* candidate : candidates) {
            const auto receiver = candidate->signature.params.empty()
                                      ? Type::unknown()
                                      : resolve(candidate->signature.params.front());
            if (std::holds_alternative<PrimitiveType>(receiver->kind) ||
                (std::holds_alternative<NamedType>(receiver->kind) &&
                 m_recordFields.contains(std::get<NamedType>(receiver->kind).name))) {
                typed.push_back({typeToString(receiver), module, candidate->backendFunction});
            }
            // A dispatcher for any receiver, or for several types at once
            // (`make TypeRef | PatternRef`): the value's owner chooses it.
            else if (
                isUndetermined(receiver) || std::holds_alternative<UnionType>(receiver->kind)) {
                generic = true;
            } else {
                return; // a receiver no guard can test
            }
        }
        if (generic) {
            if (!typed.empty() || !dispatcherOf(module)) {
                return;
            }
            alternatives.push_back({{}, module, name});
        } else {
            alternatives.insert(alternatives.end(), typed.begin(), typed.end());
        }
    }
    auto target = dispatcherTarget(*prelude);
    target.alternatives = std::move(alternatives);
    m_resolvedCalls[call] = std::move(target);
}

// A free function a `using` brings into scope beside records' own functions of
// the name, on a receiver of unknown type (`bag.get(name)` with `using Dsl`
// and `make Bag`): each record's function for a value of its type, the import
// for every other value, as the walker decides by the value. Functions of
// this unit are named as lowering emits them (`Dsl.get`, a record's bare
// dispatcher), with no module.
auto TypeChecker::importedFunctionChoice(const ast::DotCall& call, const std::string& name)
    -> std::optional<ResolvedCallTarget> {
    const auto arity = call.args.size() + call.namedArgs.size() + 1 + (call.block ? 1 : 0);
    if (!call.namedArgs.empty()) {
        return std::nullopt;
    }
    std::string imported;
    for (const auto& module : m_localModules) {
        const auto found = m_userSignatures.find(kex::mangle::qualify(module, name));
        if (found == m_userSignatures.end() || !moduleMemberImported(module, name)) {
            continue;
        }
        if (std::none_of(
                found->second.begin(), found->second.end(),
                [&](const Signature& signature) { return signature.params.size() == arity; })) {
            continue;
        }
        if (!imported.empty()) {
            return std::nullopt; // two imports: not this case
        }
        imported = module + "." + name;
    }
    if (imported.empty()) {
        return std::nullopt;
    }
    std::vector<RuntimeAlternative> alternatives;
    std::set<std::string> seen;
    const auto record = [&](const TypePtr& receiver) -> std::string {
        const auto* named = std::get_if<NamedType>(&resolve(receiver)->kind);
        return named && m_recordFields.contains(named->name) ? named->name : std::string{};
    };
    if (const auto functions = m_receiverSignatures.find(name);
        functions != m_receiverSignatures.end()) {
        for (const auto& function : functions->second) {
            if (function.params.size() == arity) {
                if (const auto type = record(function.params.front());
                    !type.empty() && m_programRecords.contains(type) && seen.insert(type).second) {
                    alternatives.push_back({type, {}, name});
                }
            }
        }
    }
    if (const auto providers = m_importedInterfaces->receiverFunctions.find(name);
        providers != m_importedInterfaces->receiverFunctions.end()) {
        for (const auto& provider : providers->second) {
            if (provider.backendArity == static_cast<int>(arity) &&
                provider.backendFunction == name && !provider.signature.params.empty()) {
                if (const auto type = record(provider.signature.params.front());
                    !type.empty() && seen.insert(type).second) {
                    alternatives.push_back(
                        {type, provider.backendModule, provider.backendFunction});
                }
            }
        }
    }
    if (alternatives.empty()) {
        return std::nullopt;
    }
    ResolvedCallTarget target;
    target.backendFunction = imported;
    target.backendArity = static_cast<int>(arity);
    target.passesReceiver = true;
    target.alternatives = std::move(alternatives);
    return target;
}

// A call of a module's receiver dispatcher, which picks the implementation
// by the value.
auto TypeChecker::dispatcherTarget(const ImportedFunction& dispatcher) -> ResolvedCallTarget {
    ResolvedCallTarget target;
    target.sourceModule = dispatcher.sourceModule;
    target.backendModule = dispatcher.backendModule;
    target.backendFunction = dispatcher.backendFunction;
    target.backendArity = dispatcher.backendArity;
    target.passesReceiver = true;
    target.paramNames = dispatcher.paramNames;
    target.defaultSources = dispatcher.defaultSources;
    return target;
}

} // namespace kex::semantic

namespace kex::semantic {

// A bare `name` that resolved to nothing in scope but is a constructor some
// module declares: it is spelled out (`FS.FileMode.Write`, or `FS.Write`), or
// brought in with `using`.
auto TypeChecker::reportConstructorOutOfScope(const std::string& name, const SourceLocation& at)
    -> bool {
    const auto owners = m_constructorOwners.find(name);
    if (owners == m_constructorOwners.end()) {
        return false;
    }
    for (const auto& owner : owners->second) {
        if (typeScopedModule(owner.module, owner.adt.substr(owner.adt.rfind('.') + 1)) ||
            topLevelTypeScoped(owner.module, owner.adt)) {
            error(
                diag::Code::TypeScopedConstructor, at, {{"name", name}, {"module", owner.module}});
            return true;
        }
    }
    for (const auto& owner : owners->second) {
        if (!owner.module.empty()) {
            error(
                diag::Code::ConstructorOutOfScope, at,
                {{"name", name}, {"type", owner.adt}, {"module", owner.module}});
            return true;
        }
    }
    return false;
}

// A module nested in another and named like the type it declares
// (`FS.Permission` with `type Permission`) scopes that type's constructors
// to the type's name. A top-level module named like its type (`module
// Validation`) does not: its constructors come in with a `using` as usual.
auto TypeChecker::typeScopedModule(const std::string& module, const std::string& type) -> bool {
    const auto dot = module.rfind('.');
    return dot != std::string::npos && !type.empty() && module.substr(dot + 1) == type;
}

auto TypeChecker::topLevelTypeScoped(const std::string& module, const std::string& adt) const
    -> bool {
    // A nested one is typeScopedModule's; a `using` of the module itself
    // brings the constructors in bare, as for any top-level module.
    if (module.empty() || module.find('.') != std::string::npos || withinModule(module) ||
        m_importedModulePaths.contains(module)) {
        return false;
    }
    return adt == module + "." + module;
}

auto TypeChecker::receiverPatternAdt(const ast::Pattern& pattern) const -> std::string {
    const auto* at = std::get_if<ast::ThisPattern>(&pattern.kind);
    const auto* ctor =
        at && at->inner ? std::get_if<ast::ConstructorPattern>(&at->inner->kind) : nullptr;
    if (!ctor) {
        return {};
    }
    // Written with its module (`@TimeUnit.Hour`): the module's constructor.
    if (!ctor->module.empty()) {
        const auto module = m_moduleConstructors.find(ctor->module);
        if (module == m_moduleConstructors.end()) {
            return {};
        }
        const auto found = module->second.find(ctor->name);
        return found == module->second.end() ? std::string{} : found->second.typeName;
    }
    const auto owner = m_adtOfConstructor.find(ctor->name);
    return owner == m_adtOfConstructor.end() ? std::string{} : owner->second;
}

auto TypeChecker::aliasedModuleType(const std::string& name) const -> std::string {
    const auto identity = name.empty() ? std::nullopt : aliasNamed(name);
    const auto alias = identity ? m_typeAliases.find(*identity) : m_typeAliases.end();
    if (alias == m_typeAliases.end() || !alias->second) {
        return {};
    }
    const auto* named = std::get_if<NamedType>(&alias->second->kind);
    return named && named->name == name + "." + name ? named->name : std::string{};
}

auto TypeChecker::moduleOfUnreachableConstructor(const std::string& name) const -> std::string {
    if (m_adtOfConstructor.contains(name)) {
        return {};
    }
    std::string declaring;
    for (const auto& [module, constructors] : m_moduleConstructors) {
        if (!constructors.contains(name)) {
            continue;
        }
        if (withinModule(module) || (!topLevelTypeScoped(module, constructors.at(name).typeName) &&
                                     moduleMemberImported(module, name, true))) {
            return {};
        }
        if (declaring.empty() || module < declaring) {
            declaring = module;
        }
    }
    return declaring;
}

auto TypeChecker::reportUnreachableConstructor(
    const std::string& name, const std::string& declaring, const SourceLocation& at) -> void {
    if (!reportConstructorOutOfScope(name, at)) {
        error(diag::Code::UnreachableConstructor, at, {{"name", name}, {"module", declaring}});
    }
}

auto TypeChecker::reportAmbiguousImports(
    const std::vector<ImportSelection>& active, const std::string& within) -> void {
    if (active.empty() || !m_programModules) {
        return;
    }
    // A type and a constructor of one name are two names (kexhq/kex#1650).
    std::vector<resolve_core::ImportScope> types(1);
    std::vector<resolve_core::ImportScope> values(1);
    for (const auto& import : active) {
        forEachImportedName(
            *m_programModules, m_importedInterfaces, within, import.module, import.alias,
            import.onlyNames, import.exceptNames,
            [&](const std::string& name, const std::string& module, const ImportedNameKind& kind) {
                const auto mergeInto = [&](std::vector<resolve_core::ImportScope>& origins) {
                    return resolve_core::mergeImportOrigin(
                        origins, name, {module, !import.onlyNames.empty(), kind.isMakeFunction});
                };
                auto merged = kind.isType ? mergeInto(types) : resolve_core::MergeOutcome{};
                if (kind.isValue) {
                    auto value = mergeInto(values);
                    if (!merged.ambiguity) {
                        merged = std::move(value);
                    }
                }
                if (!merged.ambiguity || &import != &active.back()) {
                    return;
                }
                const auto key = std::string(import.location.file) + ':' +
                                 std::to_string(import.location.line) + ':' +
                                 std::to_string(import.location.column) + ':' + name;
                if (m_reportedOnce.insert(key).second) {
                    error(
                        diag::Code::AmbiguousImportedName, import.location,
                        {{"name", name}, {"first", merged.ambiguousWith}, {"second", module}});
                }
            });
    }
}

auto TypeChecker::pushImport(ImportSelection selection) -> void {
    m_importScopeStack.back().push_back(std::move(selection));
    auto active = m_declarationImports;
    for (const auto& frame : m_importScopeStack) {
        active.insert(active.end(), frame.begin(), frame.end());
    }
    reportAmbiguousImports(active, m_currentModulePath);
}

auto TypeChecker::scopeContext() -> std::size_t {
    ScopeContext context{m_currentModulePath, m_declarationImports};
    for (const auto& frame : m_importScopeStack) {
        context.imports.insert(context.imports.end(), frame.begin(), frame.end());
    }
    auto key = context.module;
    for (const auto& import : context.imports) {
        key += '\n' + import.module + '\x1f' + import.alias.value_or("");
        for (const auto& name : import.onlyNames) {
            key += '\x1e' + name;
        }
        key += '\x1f';
        for (const auto& name : import.exceptNames) {
            key += '\x1e' + name;
        }
    }
    const auto [found, added] =
        m_scopeContextIds.try_emplace(std::move(key), m_scopeContexts.size());
    if (added) {
        m_scopeContexts.push_back(std::move(context));
    }
    return found->second;
}

auto TypeChecker::memberCompletions(const TypePtr& given, const ast::Expr& at)
    -> std::vector<MemberCompletion> {
    std::vector<MemberCompletion> offered;
    if (!given) {
        return offered;
    }
    // A type written before a dot (`Rational.`) is not a value to call
    // functions on: `Rational.floor(r)` calls the type's `floor` with a
    // Rational, and `Rational.from(5)` its module's `from`. So the members
    // asked about are those a value of the type takes, joined below by the
    // members of the modules the name reaches; the `Type` value's own
    // (`fields`, `name`) are not callable there (KEXET-0423).
    auto receiver = given;
    std::optional<std::string> namespacePath;
    if (const auto* named = std::get_if<NamedType>(&resolve(given)->kind);
        named && named->name == names::kTypeRecord && named->typeArgs.size() == 1) {
        if (auto written = ast::writtenModulePath(at)) {
            namespacePath = std::move(written);
            receiver = named->typeArgs.front();
        }
    }
    const auto names = m_scopeNames.find(&at);
    if (names == m_scopeNames.end() || names->second.context >= m_scopeContexts.size()) {
        return offered;
    }
    const auto& context = m_scopeContexts[names->second.context];

    // Every name a dot call could reach, with the signatures that say at
    // which arities to ask. Which of them a call here takes is checkCall's
    // to say; the tables only bound the question.
    std::map<std::string, std::vector<Signature>> candidates;
    const auto add = [&](const std::string& name, const Signature& signature) {
        if (name.empty() || kex::mangle::hasScope(name) || signature.params.empty() ||
            kex::startsUppercase(name)) {
            return;
        }
        candidates[name].push_back(signature);
    };
    for (const auto& [name, signatures] : m_receiverSignatures) {
        for (const auto& signature : signatures) {
            add(name, signature);
        }
    }
    for (const auto& [name, signatures] : m_userSignatures) {
        for (const auto& signature : signatures) {
            add(name, signature);
        }
    }
    if (m_importedInterfaces) {
        for (const auto& [name, functions] : m_importedInterfaces->receiverFunctions) {
            for (const auto& function : functions) {
                add(name, function.signature);
            }
        }
        for (const auto& [_, module] : m_importedInterfaces->modules) {
            for (const auto& [name, functions] : module.exports) {
                for (const auto& function : functions) {
                    add(name, function.signature);
                }
            }
        }
    }
    std::set<std::string> fields;
    if (const auto* named = std::get_if<NamedType>(&resolve(receiver)->kind)) {
        const auto identity = resolveRecordName(named->name);
        if (const auto record = m_recordFields.find(identity); record != m_recordFields.end()) {
            for (const auto& [field, _] : record->second) {
                fields.insert(field);
            }
        } else if (m_importedInterfaces) {
            // A record of a module loaded on demand (`Culture.Culture`) is
            // known from its interface, not from this program's tables
            // (kexhq/kex#700). Its names are only candidates: the probe
            // below decides each read, as it does every member's.
            if (const auto record = m_importedInterfaces->recordFieldNames.find(identity);
                record != m_importedInterfaces->recordFieldNames.end()) {
                fields.insert(record->second.begin(), record->second.end());
            }
        }
    }

    const bool servingReceiver = [&] {
        const auto* named = std::get_if<NamedType>(&resolve(receiver)->kind);
        return named && named->name == kex::names::kServerType;
    }();
    // The probe runs where `at` was checked, and takes nothing with it.
    auto savedModule = std::exchange(m_currentModulePath, context.module);
    auto savedImports = std::exchange(m_declarationImports, context.imports);
    auto savedImportStack = std::exchange(m_importScopeStack, {});
    const auto savedInMake = std::exchange(m_inMakeBlock, false);
    auto savedMakeType = std::exchange(m_currentMakeType, nullptr);
    std::vector<Diagnostic> probeDiagnostics;
    auto* savedDiagnostics = std::exchange(m_diagnostics, &probeDiagnostics);
    std::vector<int> journal;
    auto* savedJournal = std::exchange(m_substJournal, &journal);
    const auto unresolvedMark = m_unresolvedFunctions.size();
    const auto unresolvedImportsMark = m_unresolvedFunctionImports.size();

    const auto probe = [&](const std::string& name, std::size_t arity) -> TypePtr {
        std::vector<TypePtr> arguments{receiver};
        while (arguments.size() < arity) {
            arguments.push_back(freshTypeVar());
        }
        probeDiagnostics.clear();
        auto result = checkCall(name, arguments, at.location, true);
        const bool accepted =
            probeDiagnostics.empty() && m_unresolvedFunctions.size() == unresolvedMark;
        if (accepted && result) {
            result = resolvedThroughout(result);
        }
        m_unresolvedFunctions.resize(unresolvedMark);
        m_unresolvedFunctionImports.resize(unresolvedImportsMark);
        for (const int id : journal) {
            m_subst.erase(id);
        }
        journal.clear();
        return accepted ? result : nullptr;
    };
    // `.try` is syntax, not a function, and applies where its rule does.
    if (auto payload = namespacePath ? nullptr : tryPayload(receiver)) {
        Signature signature;
        signature.name = names::kTryKeyword;
        signature.params = {receiver};
        signature.result = payload;
        offered.push_back({signature.name, signature, payload, false});
    }
    // So is `.is?(T)`, on any value: the checker's own call
    // (findCompileTimeIntrinsic), not a function anything declares.
    if (!namespacePath) {
        Signature signature;
        signature.name = names::kTypeTestCall;
        signature.params = {receiver, Type::named(names::kTypeRecord)};
        signature.result = Type::boolean();
        offered.push_back({signature.name, signature, signature.result, false});
    }
    for (const auto& field : namespacePath ? std::set<std::string>{} : fields) {
        if (auto result = probe(field, 1)) {
            Signature signature;
            signature.name = field;
            signature.params = {receiver};
            signature.result = result;
            offered.push_back({field, std::move(signature), std::move(result), true});
        }
    }
    for (const auto& [name, signatures] : candidates) {
        if (fields.contains(name)) {
            continue;
        }
        std::set<std::size_t> arities;
        for (const auto& signature : signatures) {
            arities.insert(signature.params.size());
            if (signature.requiredParams) {
                arities.insert(*signature.requiredParams);
            }
        }
        for (const auto arity : arities) {
            if (arity == 0) {
                continue;
            }
            if (auto result = probe(name, arity)) {
                // The signature this receiver takes at this arity: `min` on a
                // list is the list's, not the first `min` of one argument the
                // tables hold (Range's), which completion then showed.
                auto chosen = std::find_if(
                    signatures.begin(), signatures.end(), [&](const Signature& signature) {
                        return signature.params.size() == arity &&
                               argMatchesParam(receiver, signature.params.front());
                    });
                if (chosen == signatures.end()) {
                    chosen = std::find_if(
                        signatures.begin(), signatures.end(), [&](const Signature& signature) {
                            return signature.params.size() == arity;
                        });
                }
                const auto& signature = chosen != signatures.end() ? *chosen : signatures.front();
                const bool slot = servingReceiver && m_slotFunctionNames.contains(name);
                // A slot is declared on the state: its handler's signature
                // (the state first) says whether it was written `foul`.
                bool declaredFoul = signature.isFoul;
                if (slot) {
                    for (const auto& handler : signatures) {
                        if (handler.params.size() == arity &&
                            !argMatchesParam(receiver, handler.params.front())) {
                            declaredFoul = handler.isFoul;
                            break;
                        }
                    }
                }
                offered.push_back({name, signature, std::move(result), false, slot, declaredFoul});
                break;
            }
        }
    }

    // A type written before a dot (`Rational.`) also names the modules a
    // qualified call there reaches (`Rational.from` is the nested
    // `Rational.Rational`'s), so their members are offered beside the
    // type's: the union of the two, as a call can reach either. An operator
    // is not written after a type's dot, so it is left out.
    if (namespacePath) {
        std::erase_if(offered, [](const MemberCompletion& member) {
            return member.name.empty() ||
                   !(std::isalpha(static_cast<unsigned char>(member.name[0])) ||
                     member.name[0] == '_');
        });
        if (const auto& written = namespacePath) {
            const auto resolved = resolveModulePath(*written, "");
            auto modules = sameNameModules(*written, resolved);
            modules.insert(modules.begin(), resolved);
            // The module declared beside the type shares its identity
            // (`Rational.Rational` for the record and the module that holds
            // `from`), and the prelude reaches it without a `using`.
            if (const auto* type = std::get_if<NamedType>(&resolve(receiver)->kind);
                type && std::find(modules.begin(), modules.end(), type->name) == modules.end()) {
                modules.insert(modules.begin(), type->name);
            }
            std::set<std::string> seen;
            for (const auto& member : offered) {
                seen.insert(member.name);
            }
            const auto offer = [&](const std::string& name, const Signature& signature) {
                if (name.empty() || !seen.insert(name).second) {
                    return;
                }
                offered.push_back({name, signature, signature.result, false});
            };
            for (const auto& module : modules) {
                if (m_localModules.contains(module)) {
                    for (const auto& [_, signatures] : m_userSignatures) {
                        for (const auto& signature : signatures) {
                            if (signature.declaringModule == module &&
                                signature.makeModule.empty()) {
                                offer(signature.name, signature);
                            }
                        }
                    }
                }
                if (!m_importedInterfaces) {
                    continue;
                }
                for (const auto& key : {module, names::moduleAtom(module)}) {
                    const auto interface = m_importedInterfaces->modules.find(key);
                    if (interface == m_importedInterfaces->modules.end()) {
                        continue;
                    }
                    for (const auto& [name, functions] : interface->second.exports) {
                        if (!functions.empty()) {
                            offer(name, functions.front().signature);
                        }
                    }
                }
            }
        }
    }

    m_currentModulePath = std::move(savedModule);
    m_declarationImports = std::move(savedImports);
    m_importScopeStack = std::move(savedImportStack);
    m_inMakeBlock = savedInMake;
    m_currentMakeType = std::move(savedMakeType);
    m_diagnostics = savedDiagnostics;
    m_substJournal = savedJournal;
    return offered;
}

auto TypeChecker::bareCompletions(const ast::Expr& at) -> std::vector<std::string> {
    const auto names = m_scopeNames.find(&at);
    if (names == m_scopeNames.end() || names->second.context >= m_scopeContexts.size()) {
        return {};
    }
    const auto& context = m_scopeContexts[names->second.context];

    // Every name a bare use could mean; which of them one here reaches is
    // bareNameDeclared's to say.
    std::set<std::string> candidates;
    const auto addPath = [&](const std::string& path) {
        // A module is named by its first segment (`Net` of `Net.HTTP`).
        if (!path.empty()) {
            candidates.insert(path.substr(0, path.find('.')));
        }
    };
    for (const auto& [name, _] : m_userSignatures) {
        if (!kex::mangle::hasScope(name)) {
            candidates.insert(name);
        }
    }
    candidates.insert(m_topLevelValueNames.begin(), m_topLevelValueNames.end());
    for (const auto& [name, _] : m_declaredTypeArity) {
        if (!kex::mangle::hasScope(name)) {
            candidates.insert(name);
        }
    }
    for (const auto& [name, _] : m_constructorOwners) {
        candidates.insert(name);
    }
    for (const auto& [_, constructors] : m_moduleConstructors) {
        for (const auto& [name, _constructor] : constructors) {
            candidates.insert(name);
        }
    }
    for (const auto& module : m_localModules) {
        addPath(module);
    }
    if (m_importedInterfaces) {
        for (const auto& [path, module] : m_importedInterfaces->modules) {
            addPath(path);
            for (const auto& [name, _] : module.exports) {
                candidates.insert(name);
            }
        }
        for (const auto& adt : m_importedInterfaces->adts) {
            candidates.insert(adt.constructors.begin(), adt.constructors.end());
        }
    }

    // What a bare CALL reaches that a bare reference does not: a module's
    // function brought in by the prelude or a `using` (`die("x")`, `sqrt(2)`
    // under `using Math`). A receiver function reached by UFCS needs its
    // argument, and is offered after a dot.
    const auto bareCallReaches = [&](const std::string& name) {
        if (bareFunctionReachable(name)) {
            return true;
        }
        if (!m_importedInterfaces) {
            return false;
        }
        for (const auto& [path, module] : m_importedInterfaces->modules) {
            const auto found = module.exports.find(name);
            if (found == module.exports.end() || found->second.empty()) {
                continue;
            }
            if (module.automaticImport || withinModule(path) ||
                moduleMemberImported(path, name, true)) {
                return true;
            }
        }
        return false;
    };
    auto savedModule = std::exchange(m_currentModulePath, context.module);
    auto savedImports = std::exchange(m_declarationImports, context.imports);
    auto savedImportStack = std::exchange(m_importScopeStack, {});
    const auto savedInMake = std::exchange(m_inMakeBlock, false);
    // Every declaration is registered by now; a later pass (the names of a
    // merged dependency) can leave the flag down, and with it down every
    // name counts as declared.
    const auto savedRegistered = std::exchange(m_declarationsRegistered, true);
    std::set<std::string> offered(names->second.bound.begin(), names->second.bound.end());
    for (const auto& name : candidates) {
        // A dotted path is a qualified name (`Assert.equal`), not a bare one.
        if (!name.empty() && name.find('.') == std::string::npos &&
            (bareNameDeclared(name) || bareCallReaches(name))) {
            offered.insert(name);
        }
    }
    m_currentModulePath = std::move(savedModule);
    m_declarationImports = std::move(savedImports);
    m_importScopeStack = std::move(savedImportStack);
    m_declarationsRegistered = savedRegistered;
    m_inMakeBlock = savedInMake;
    // `new` is bound in every make block's scope, `_` is no name.
    offered.erase("_");
    return {offered.begin(), offered.end()};
}

auto TypeChecker::recordNames(const ast::Expr& expr) -> void {
    const auto context = scopeContext();
    auto& names = m_scopeNames[&expr];
    names = {{}, context};
    for (const auto& scope : m_scopeStack) {
        auto bound = scope.names();
        names.bound.insert(names.bound.end(), bound.begin(), bound.end());
    }
    names.bound.insert(names.bound.end(), m_topLevelValueNames.begin(), m_topLevelValueNames.end());
    if (m_inMakeBlock) {
        names.bound.push_back("new");
    }

    const std::string* name = nullptr;
    if (const auto* identifier = std::get_if<ast::Identifier>(&expr.kind)) {
        name = &identifier->name;
    } else if (const auto* upper = std::get_if<ast::UpperIdentifier>(&expr.kind)) {
        name = &upper->name;
    } else if (const auto* call = std::get_if<ast::FunctionCall>(&expr.kind)) {
        name = &call->name;
    } else if (const auto* tagged = std::get_if<ast::TaggedLiteral>(&expr.kind)) {
        name = &tagged->tag;
    } else if (const auto* capture = std::get_if<ast::CurryExpr>(&expr.kind)) {
        if (capture->module.empty() && !capture->isOperator) {
            name = &capture->name;
        }
    } else if (const auto* function = std::get_if<ast::DotCall>(&expr.kind)) {
        if (function->receiver &&
            std::holds_alternative<ast::UpperIdentifier>(function->receiver->kind)) {
            m_namespaceRoots.insert(function->receiver.get());
        }
    }
    if (!name || name->empty() || *name == "_" || m_namespaceRoots.contains(&expr)) {
        return;
    }
    if (std::find(names.bound.begin(), names.bound.end(), *name) != names.bound.end()) {
        return;
    }
    m_nameUses[&expr] = context;
}

namespace {
// The codes of an undefined name, one set per kind of name a caller says
// it looked for ("function", "variable", ...).
struct UndefinedCodes {
    diag::Code plain;
    diag::Code hint;
    diag::Code notImported;
    diag::Code privateTo;
    diag::Code notVisible;
    diag::Code fileLocal;
};

auto undefinedCodes(const std::string& what) -> const UndefinedCodes& {
    using C = diag::Code;
    static const UndefinedCodes name{
        C::UndefinedName,        C::UndefinedNameHint,       C::UndefinedNameNotImported,
        C::UndefinedNamePrivate, C::UndefinedNameNotVisible, C::UndefinedNameFileLocal};
    static const UndefinedCodes constructorOrType{
        C::UndefinedConstructorOrType,
        C::UndefinedConstructorOrTypeHint,
        C::UndefinedConstructorOrTypeNotImported,
        C::UndefinedConstructorOrTypePrivate,
        C::UndefinedConstructorOrTypeNotVisible,
        C::UndefinedConstructorOrTypeFileLocal};
    static const UndefinedCodes variable{C::UndefinedVariable,
                                         C::UndefinedVariableHint,
                                         C::UndefinedVariableNotImported,
                                         C::UndefinedVariablePrivate,
                                         C::UndefinedVariableNotVisible,
                                         C::UndefinedNameFileLocal};
    static const UndefinedCodes function{C::UndefinedFunction,
                                         C::UndefinedFunctionHint,
                                         C::UndefinedFunctionNotImported,
                                         C::UndefinedFunctionPrivate,
                                         C::UndefinedFunctionNotVisible,
                                         C::UndefinedFunctionFileLocal};
    static const UndefinedCodes tag{
        C::UndefinedTag,        C::UndefinedTagHint,       C::UndefinedTagNotImported,
        C::UndefinedTagPrivate, C::UndefinedTagNotVisible, C::UndefinedNameFileLocal};
    if (what == "constructor or type") {
        return constructorOrType;
    }
    if (what == "variable") {
        return variable;
    }
    if (what == "function") {
        return function;
    }
    if (what == "tag") {
        return tag;
    }
    return name;
}
} // namespace

auto TypeChecker::reportOtherFilesTopLevel(
    const std::string& what, const std::string& name, const SourceLocation& at) -> bool {
    const auto found = m_fileLocalTopLevel.find(name);
    if (found == m_fileLocalTopLevel.end() || found->second == at.file || lookupVar(name)) {
        return false;
    }
    const auto code = undefinedCodes(what).fileLocal;
    diag::Args args = {
        {"name", name}, {"file", std::filesystem::path(found->second).filename().string()}};
    const auto key = std::string(at.file) + ':' + std::to_string(at.line) + ':' +
                     std::to_string(at.column) + ':' + diag::render(code, args);
    if (m_reportedOnce.insert(key).second) {
        error(code, at, std::move(args));
    }
    return true;
}

// An inferred Result fails with whatever its body's `.try`s and its own
// `Error(…)`s do: `Ok(parse(s).try)` alone does not say with what.
auto TypeChecker::withTriedErrors(
    const TypePtr& body, const std::vector<std::pair<SourceLocation, TypePtr>>& tries) const
    -> TypePtr {
    const auto errorOf = [&](const TypePtr& type) -> TypePtr {
        const auto known = resolve(type);
        const auto* named = std::get_if<NamedType>(&known->kind);
        return named && named->name == names::kResultType && named->typeArgs.size() == 2
                   ? resolve(named->typeArgs[1])
                   : nullptr;
    };
    auto joined = errorOf(body);
    if (!joined) {
        return body;
    }
    for (const auto& [_, operand] : tries) {
        const auto error = errorOf(operand);
        if (!error || argMatchesParam(error, joined)) {
            if (error && isUndetermined(joined)) {
                joined = error;
            }
            continue;
        }
        joined = argMatchesParam(joined, error) ? error : unionOf(joined, error);
    }
    const auto known = resolve(body);
    return Type::named(names::kResultType, {std::get<NamedType>(known->kind).typeArgs[0], joined});
}

// A function with no declared result whose own `.try` can fail leaves with
// the failure: `None` for an Optional's, `Error(e)` for a Result's. Its result
// says so, and so must its success: nothing is wrapped for it, and a body
// ending in a plain value is refused. So is one that mixes an Optional's
// `.try` with a Result's: no one result holds both failures.
auto TypeChecker::inferredFailingResult(
    const std::string& who,
    const std::vector<ast::ExprPtr>& bodyExprs,
    const std::vector<std::pair<SourceLocation, TypePtr>>& tries,
    const TypePtr& body,
    BodyKind kind) -> TypePtr {
    // Its failure stops the build, so it holds what succeeds.
    if (kind == BodyKind::Constant) {
        return body;
    }
    const bool isFunction = kind == BodyKind::Function;
    // A body whose type is undetermined (a `match` whose arms all `return`)
    // says nothing yet; only one known to hold the failure stands as it is.
    if (!isUndetermined(body) && holdsFailure(body)) {
        const auto holding = withTriedErrors(body, tries);
        // It holds its own kind of failure, as a declared one does: a `None`
        // cannot leave a body that answers a Result.
        if (kind != BodyKind::Test) {
            refuseUnheldTries(who, holding, tries);
        }
        return holding;
    }
    TypePtr errorType;
    bool optional = false;
    bool result = false;
    for (const auto& [_, operand] : tries) {
        const auto failing = resolve(operand);
        const auto* named = std::get_if<NamedType>(&failing->kind);
        if (std::holds_alternative<OptionalType>(failing->kind) ||
            (named && named->name == names::kOptionalType)) {
            optional = true;
        } else if (named && named->name == names::kResultType && named->typeArgs.size() == 2) {
            result = true;
            if (!errorType) {
                errorType = named->typeArgs[1];
            }
        } else {
            return body;
        }
    }
    const auto& first = tries.front().first;
    const auto returns =
        isFunction && std::any_of(bodyExprs.begin(), bodyExprs.end(), [](const ast::ExprPtr& e) {
            return e && ast::anyExpr(*e, [](const ast::Expr& node) {
                       // A block's `return` leaves the function too (kexhq/kex#408).
                       return std::holds_alternative<ast::ReturnExpr>(node.kind);
                   });
        });
    const auto refuse = [&](diag::Code code) {
        // A body whose every branch leaves with `return` is Never: it says no
        // more about the result than an undetermined one does.
        const bool unknownResult =
            isUndetermined(body) || std::holds_alternative<NeverType>(resolve(body)->kind);
        const auto shown = unknownResult ? std::string{"T"} : typeToString(body);
        error(code, first, {{"name", who}, {"type", shown}});
        return body;
    };
    // No one result holds both failures. A test's body has no reader but the
    // test itself, which fails with either.
    if (optional && result) {
        return kind == BodyKind::Test ? body
                                      : refuse(
                                            isFunction ? diag::Code::TryMixedFailuresUndeclared
                                                       : diag::Code::TryMixedFailuresBlock);
    }
    if (returns) {
        return refuse(diag::Code::TryReturnsUndeclared);
    }
    // A value of a letter the signature writes (`xs: [A]`) is plain, whatever
    // the letter becomes.
    const auto letter = typeVariableId(resolve(body));
    const bool ofLetter = letter && m_rigidVars.contains(*letter);
    if (isUndetermined(body) && !ofLetter) {
        return body;
    }
    const auto holder =
        optional ? Type::optional(body)
                 : Type::named(names::kResultType, {body, errorType ? errorType : Type::unknown()});
    // A body that never ends has no success to write, and a test takes its
    // block's outcome itself.
    const auto produced = resolve(body);
    if (kind == BodyKind::Test || std::holds_alternative<NeverType>(produced->kind)) {
        return holder;
    }
    const auto& last = *bodyExprs.back();
    const std::string wrapper = optional ? "Just" : "Ok";
    const auto* primitive = std::get_if<PrimitiveType>(&produced->kind);
    const bool isVoid = primitive && primitive->kind == PrimitiveType::Void;
    const auto fix = std::holds_alternative<ast::TryExpr>(last.kind)
                         ? std::string{"leave out this last `.try`"}
                     : isVoid ? "end it with `" + wrapper + "(())`"
                              : "write `" + wrapper + "(...)` around it";
    diag::Args fields{
        {"expected", typeToString(holder)}, {"actual", typeToString(produced)}, {"fix", fix}};
    if (isFunction) {
        fields.emplace_back("name", who);
    }
    error(
        isFunction ? diag::Code::TrySuccessNotWrapped : diag::Code::TrySuccessNotWrappedBlock,
        last.location, std::move(fields));
    return holder;
}

// A failed `.try` leaves its body with the failure as the result. A declared
// result that is no Result and no Optional has nowhere to put it: a caller
// would get an `Error` where a `User` was promised.
//
// One that is a Result or an Optional holds only its own kind of failure:
// an Optional's `.try` fails with `None`, which no Result can be, and a
// Result's with `Error(e)`, which no Optional can be, and whose `e` the
// declared error type must take. Nothing converts one into the other
// (kexhq/kex#875, kexhq/kex#1012).
namespace {
enum class FailureKind { Undetermined, Optional, Result, Neither };

auto failureKind(const TypePtr& type) -> FailureKind {
    if (isUndetermined(type)) {
        return FailureKind::Undetermined;
    }
    if (std::holds_alternative<OptionalType>(type->kind)) {
        return FailureKind::Optional;
    }
    if (const auto* named = std::get_if<NamedType>(&type->kind)) {
        if (named->name == names::kOptionalType) {
            return FailureKind::Optional;
        }
        if (named->name == names::kResultType) {
            return FailureKind::Result;
        }
    }
    return FailureKind::Neither;
}

// A Result's error type, or null when it is not written down.
auto resultErrorType(const TypePtr& type) -> TypePtr {
    const auto* named = std::get_if<NamedType>(&type->kind);
    return named && named->typeArgs.size() > 1 ? named->typeArgs[1] : nullptr;
}
} // namespace

auto TypeChecker::refuseUnheldTries(
    const std::string& who,
    const TypePtr& declared,
    const std::vector<std::pair<SourceLocation, TypePtr>>& tries) -> void {
    const auto promised = resolve(declared);
    if (holdsFailure(promised)) {
        const auto held = failureKind(promised);
        for (const auto& [at, operand] : tries) {
            const auto tried = resolve(operand);
            const auto kind = failureKind(tried);
            std::string failure;
            if (held == FailureKind::Result && kind == FailureKind::Optional) {
                failure = "`None`";
            } else if (held == FailureKind::Optional && kind == FailureKind::Result) {
                const auto errorType = resultErrorType(tried);
                failure = "`Error(" + (errorType ? typeToString(resolve(errorType)) : "_") + ")`";
            } else if (held == FailureKind::Result && kind == FailureKind::Result) {
                const auto errorType = resultErrorType(tried);
                const auto heldError = resultErrorType(promised);
                if (!errorType || !heldError || isUndetermined(resolve(errorType)) ||
                    isUndetermined(resolve(heldError)) ||
                    argMatchesParam(resolve(errorType), resolve(heldError))) {
                    continue;
                }
                failure = "`Error(" + typeToString(resolve(errorType)) + ")`";
            } else {
                continue;
            }
            const diag::Args fields{
                {"operand", typeToString(tried)},
                {"failure", failure},
                {"type", typeToString(promised)}};
            if (who.empty()) {
                error(diag::Code::TryFailureOtherKindBlock, at, fields);
            } else {
                auto named = fields;
                named.emplace_back("name", who);
                error(diag::Code::TryFailureOtherKind, at, named);
            }
        }
        return;
    }
    for (const auto& [at, _] : tries) {
        if (who.empty()) {
            error(diag::Code::TryFailureNotHeldBlock, at, {{"type", typeToString(promised)}});
        } else {
            error(
                diag::Code::TryFailureNotHeld, at,
                {{"name", who}, {"type", typeToString(promised)}});
        }
    }
}

// A block is a function boundary for `.try` as a named function is: its
// failure is the block's result (`xs.map { |x| find(x).try }` hands `map` an
// `Error` among the values). So the same rules hold. A declared result must
// be able to hold the failure, and an undeclared one is inferred to. A
// block's `return` leaves the function it is written in, not the block, so
// it refuses nothing here.
auto TypeChecker::blockFailingResult(
    const ast::Lambda& block,
    const std::vector<std::pair<SourceLocation, TypePtr>>& tries,
    const TypePtr& type) -> TypePtr {
    if (tries.empty() || block.rescue || block.collection || block.body.empty() ||
        !block.body.back()) {
        return type;
    }
    auto& failures = m_blockFailures[&block];
    failures.clear();
    for (const auto& [at, _] : tries) {
        failures.push_back(at);
    }
    if (block.returnAnnotation) {
        refuseUnheldTries({}, type, tries);
        return type;
    }
    return inferredFailingResult(
        {}, block.body, tries, type, m_testBlock == &block ? BodyKind::Test : BodyKind::Block);
}

auto TypeChecker::bareFunctionReachable(const std::string& name) const -> bool {
    std::vector<Signature> visible;
    std::set<std::string> hidden;
    const auto* reached = reachableFreeFunctions(name, false, visible, hidden);
    return reached && !reached->empty();
}

auto TypeChecker::captureNameKnown(const std::string& name) const -> bool {
    for (const auto& [_, trait] : m_traits.all()) {
        for (const auto& required : trait.requiredFunctions) {
            if (required.name == name) {
                return true;
            }
        }
        if (std::find(trait.defaultFunctions.begin(), trait.defaultFunctions.end(), name) !=
            trait.defaultFunctions.end()) {
            return true;
        }
    }
    for (const auto& [_, fields] : m_recordFields) {
        if (fields.count(name)) {
            return true;
        }
    }
    if (m_importedInterfaces) {
        for (const auto& [_, fields] : m_importedInterfaces->recordFieldNames) {
            if (fields.count(name)) {
                return true;
            }
        }
    }
    return false;
}

auto TypeChecker::bareNameDeclared(const std::string& name) const -> bool {
    if (!m_declarationsRegistered) {
        return true;
    }
    if (m_topLevelValueNames.contains(name) || bareFunctionReachable(name)) {
        return true;
    }
    // The block's own type's functions, not another type's of the name.
    if (ownFunctionOfMake(name)) {
        return true;
    }
    // A function of a module compiled apart, where a `using` brings its
    // names in bare (`as:` alone does not).
    if (m_importedInterfaces) {
        for (const auto& [moduleName, module] : m_importedInterfaces->modules) {
            if (module.compiledApart && module.exports.count(name) &&
                moduleMemberImported(moduleName, name, true)) {
                return true;
            }
        }
    }
    // A type or a module, named as a value (`x.to(Binary)`), and a
    // constructor the prelude brings in.
    if (name.empty() || !kex::startsUppercase(name)) {
        return false;
    }
    // A constructor declared in a module is reached inside it or under a
    // `using` of it, as a use of it is resolved: counted anywhere, completion
    // offered `Template`'s `UndefinedVariable` in every file, and the use was
    // then refused (reportConstructorOutOfScope).
    const auto owners = m_constructorOwners.find(name);
    const bool ownerVisible =
        owners != m_constructorOwners.end() &&
        std::any_of(owners->second.begin(), owners->second.end(), [&](const auto& owner) {
            return owner.module.empty() || withinModule(owner.module) ||
                   moduleMemberImported(owner.module, name, true);
        });
    if (namesKnownType(name) || namesDeclaredType(name, name) || ownerVisible) {
        return true;
    }
    // A module the program declares, named by its first segment (`Net` of
    // `Net.HTTP`), as an imported one is below: completion offered `Math`
    // but not the file's own `Haversine`.
    if (std::any_of(m_localModules.begin(), m_localModules.end(), [&](const std::string& module) {
            return module.substr(0, module.find('.')) == name;
        })) {
        return true;
    }
    // A module's constructor, inside the module or under a `using` of it.
    for (const auto& [module, constructors] : m_moduleConstructors) {
        if (constructors.count(name) &&
            (withinModule(module) || moduleMemberImported(module, name, true))) {
            return true;
        }
    }
    if (!m_importedInterfaces) {
        return false;
    }
    if (m_importedInterfaces->modules.count(name)) {
        return true;
    }
    for (const auto& adt : m_importedInterfaces->adts) {
        if (std::find(adt.constructors.begin(), adt.constructors.end(), name) !=
                adt.constructors.end() &&
            owners == m_constructorOwners.end()) {
            return true;
        }
    }
    // What the prelude brings in bare. A constant of one of its modules
    // (`TimeUnit.Hour`, `Math.PI`) is not: it is written with its module, or
    // under a `using` of it.
    return std::any_of(
        m_importedInterfaces->modules.begin(), m_importedInterfaces->modules.end(),
        [&](const auto& module) {
            const auto exports = module.second.exports.find(name);
            return module.second.automaticImport && exports != module.second.exports.end() &&
                   std::any_of(
                       exports->second.begin(), exports->second.end(),
                       [&](const ImportedFunction& function) {
                           return function.isConstructor || function.sourceModule.empty() ||
                                  withinModule(function.sourceModule) ||
                                  moduleMemberImported(function.sourceModule, name, true);
                       });
        });
}

auto TypeChecker::reportUndefined(
    const std::string& what, const std::string& name, const SourceLocation& at) -> void {
    // The names in reach, nearest scope first, then the program's own.
    std::vector<std::string> candidates;
    for (auto scope = m_scopeStack.rbegin(); scope != m_scopeStack.rend(); ++scope) {
        auto names = scope->names();
        std::sort(names.begin(), names.end());
        candidates.insert(candidates.end(), names.begin(), names.end());
    }
    std::vector<std::string> declared;
    for (const auto& [function, _] : m_userSignatures) {
        if (!kex::mangle::hasScope(function)) {
            declared.push_back(function);
        }
    }
    declared.insert(declared.end(), m_topLevelValueNames.begin(), m_topLevelValueNames.end());
    std::sort(declared.begin(), declared.end());
    candidates.insert(candidates.end(), declared.begin(), declared.end());
    std::erase(candidates, name);
    const auto& codes = undefinedCodes(what);
    // A module declares it, but not where this can see: name that module
    // rather than guess at a spelling.
    std::vector<Signature> visible;
    std::set<std::string> hidden;
    reachableFreeFunctions(name, false, visible, hidden);
    hidden.erase("");
    if (hidden.size() == 1) {
        const auto& module = *hidden.begin();
        if (m_privateFreeFunctions.contains(module + "\n" + name)) {
            error(codes.privateTo, at, {{"name", name}, {"module", module}});
        } else {
            error(codes.notImported, at, {{"name", name}, {"module", module}});
        }
    } else if (!hidden.empty()) {
        std::string owners;
        for (const auto& module : hidden) {
            owners += (owners.empty() ? "`" : ", `") + module + "." + name + "`";
        }
        error(codes.notVisible, at, {{"name", name}, {"owners", owners}});
    } else if (const auto hint = closestName(name, candidates); !hint.empty()) {
        error(codes.hint, at, {{"name", name}, {"hint", hint}});
    } else {
        error(codes.plain, at, {{"name", name}});
    }
}

auto TypeChecker::reportUnreachedName(
    const std::string& what,
    const std::string& name,
    const std::vector<std::string>& candidates,
    const SourceLocation& at) -> void {
    const auto& codes = undefinedCodes(what);
    if (candidates.size() == 1) {
        error(
            codes.notImported, at,
            {{"name", name}, {"module", kex::mangle::scopeOf(candidates.front())}});
        return;
    }
    std::string owners;
    for (const auto& candidate : candidates) {
        owners += (owners.empty() ? "`" : ", `") + candidate + "`";
    }
    error(codes.notVisible, at, {{"name", name}, {"owners", owners}});
}

} // namespace kex::semantic

namespace kex::semantic {

// Whether a type name an annotation wrote names a declared type: one this
// program declares (at top level by its name, in a module by its identity or
// its name), a record or sum type the checker registered, or one an imported
// interface exports.
auto TypeChecker::namesDeclaredType(const std::string& qualified, const std::string& last) const
    -> bool {
    // `This` in a trait names whichever type implements it.
    if (last == names::kThisType || builtinType(last) || isPrimitiveTypeName(last)) {
        return true;
    }
    if (m_traits.lookup(qualified)) {
        return true;
    }
    if (m_declaredTypeNames.count(qualified) || m_declaredTypeNames.count(last) ||
        m_moduleTypeIdentities.count(qualified) || m_recordFields.count(qualified) ||
        m_adtVariants.count(qualified)) {
        return true;
    }
    return m_importedInterfaces && (m_importedInterfaces->typeNames.count(qualified) ||
                                    m_importedInterfaces->typeNames.count(last));
}

// An annotation naming no type the checker could resolve, reported once per
// written name however often it is resolved.
auto TypeChecker::reportUnknownType(const ast::TypeName& name, const SourceLocation& at) -> void {
    if (!m_reportUnknownTypes || !m_reportedUnknownTypes.insert(&name).second) {
        return;
    }
    // Out of reach is decided by the `using`s around the name, here.
    auto unreached = name.parts.size() == 1 ? unreachedImportedTypes(name.parts.front())
                                            : std::vector<std::string>{};
    // While declarations are still being registered a name may be one
    // registered later (a trait an ADT payload names): judged once they all
    // are (reportPendingUnknownTypes).
    if (!m_declarationsRegistered) {
        m_pendingUnknownTypes.push_back({&name, at, std::move(unreached)});
        return;
    }
    if (!reportUnreachedType(name, unreached, at)) {
        error(diag::Code::UnknownType, at, {{"name", name.dotted()}});
    }
}

// A bare name only a module nobody imported here declares says which module
// that is (`Input` of `Parsing.Input`): the type is not unknown, it is out of
// reach.
auto TypeChecker::reportUnreachedType(
    const ast::TypeName& name, const std::vector<std::string>& unreached, const SourceLocation& at)
    -> bool {
    if (name.parts.size() != 1 || unreached.empty() || bareTypeDeclared(name.parts.front())) {
        return false;
    }
    // One module has it: name the spelling that reaches it, and the `using`
    // that would let it be written bare.
    if (unreached.size() == 1) {
        error(
            diag::Code::UndefinedConstructorOrTypeNotUsed, at,
            {{"name", name.parts.front()}, {"module", kex::mangle::scopeOf(unreached.front())}});
        return true;
    }
    reportUnreachedName("constructor or type", name.parts.front(), unreached, at);
    return true;
}

auto TypeChecker::reportPendingUnknownTypes() -> void {
    m_declarationsRegistered = true;
    for (const auto& pending : m_pendingUnknownTypes) {
        const auto& name = *pending.name;
        if (reportUnreachedType(name, pending.unreached, pending.at)) {
            continue;
        }
        if (!namesDeclaredType(name.dotted(), name.parts.empty() ? "" : name.parts.back())) {
            error(diag::Code::UnknownType, pending.at, {{"name", name.dotted()}});
        }
    }
    m_pendingUnknownTypes.clear();
}

} // namespace kex::semantic

namespace kex::semantic {

// A contract's type letters, still inference variables when it is resolved,
// as a generalized signature numbers them (`A` is -1, `B` -2, ...): by first
// appearance, parameters then result. What an interface states it as.
auto TypeChecker::quantifiedContract(const Signature& contract) const -> Signature {
    std::unordered_map<int, int> letters;
    std::function<TypePtr(const TypePtr&)> quantify = [&](const TypePtr& type) -> TypePtr {
        if (!type) {
            return type;
        }
        const auto resolved = resolve(type);
        if (const auto* variable = std::get_if<TypeVar>(&resolved->kind)) {
            if (isGenericLetter(*variable)) {
                return resolved;
            }
            const auto [letter, _] =
                letters.try_emplace(variable->id, -static_cast<int>(letters.size()) - 1);
            return Type::genericLetter(letter->second);
        }
        return mapTypeChildren(resolved, quantify);
    };
    Signature quantified = contract;
    for (auto& param : quantified.params) {
        param = quantify(param);
    }
    quantified.result = quantify(quantified.result);
    return quantified;
}

} // namespace kex::semantic

namespace kex::semantic {

// The constructor an enclosing module declares under the bare name `name`,
// innermost module first. It comes before a top-level constructor of the same
// spelling: inside Control.Retry, `Done(value)` is Retry.Decision's, not the
// prelude's nullary `Async.Done`.
auto TypeChecker::enclosingModuleConstructor(const std::string& name) const
    -> const ModuleConstructor* {
    for (auto scope = m_currentModulePath; !scope.empty();) {
        if (const auto module = m_moduleConstructors.find(scope);
            module != m_moduleConstructors.end()) {
            if (const auto found = module->second.find(name); found != module->second.end()) {
                return &found->second;
            }
        }
        const auto dot = scope.rfind('.');
        if (dot == std::string::npos) {
            break;
        }
        scope.resize(dot);
    }
    return nullptr;
}

// Whether constructors of different arities share the spelling `name`
// (`ReadFailed` of ReadError, nullary, and of FS.FileError, with a path).

auto TypeChecker::constructorArityOf(const std::string& adt, const std::string& name) const
    -> std::optional<std::size_t> {
    if (const auto owners = m_constructorOwners.find(name); owners != m_constructorOwners.end()) {
        for (const auto& owner : owners->second) {
            if (owner.adt == adt) {
                return owner.arity;
            }
        }
    }
    for (const auto& [module, constructors] : m_moduleConstructors) {
        if (const auto constructor = constructors.find(name);
            constructor != constructors.end() && constructor->second.typeName == adt) {
            return constructor->second.arity;
        }
    }
    // One declared at file level, or the prelude's.
    const auto owner = m_adtOfConstructor.find(name);
    const auto bare = m_constructorArity.find(name);
    return owner != m_adtOfConstructor.end() && owner->second == adt &&
                   bare != m_constructorArity.end()
               ? std::optional{bare->second}
               : std::nullopt;
}

auto TypeChecker::spellingHasSeveralArities(const std::string& name) const -> bool {
    std::set<std::size_t> arities;
    if (const auto owners = m_constructorOwners.find(name); owners != m_constructorOwners.end()) {
        for (const auto& owner : owners->second) {
            arities.insert(owner.arity);
        }
    }
    // The program's own: at file level, and in the modules in scope here
    // (`Crashed` of a used module beside the prelude's `Crashed(Crash)`).
    if (const auto bare = m_constructorArity.find(name); bare != m_constructorArity.end()) {
        arities.insert(bare->second);
    }
    for (const auto& [module, constructors] : m_moduleConstructors) {
        if (const auto constructor = constructors.find(name);
            constructor != constructors.end() &&
            (withinModule(module) || moduleMemberImported(module, name))) {
            arities.insert(constructor->second.arity);
        }
    }
    return arities.size() > 1;
}

} // namespace kex::semantic

namespace kex::semantic {

// The type a `make` block's functions belong to, as one key for every block
// of it: `make String` and `make String, implement: Monoid` are one type's.
auto TypeChecker::makeTargetKey(const TypePtr& receiver) const -> std::string {
    // The key trait implementations are filed under: one notion of which type.
    return m_traits.implementorKey(resolve(receiver));
}

auto TypeChecker::ownTargetKey(const TypePtr& receiver) const -> std::string {
    const auto resolved = resolve(receiver);
    // A type variable is any type: `_` in every block alike.
    const auto part = [&](const TypePtr& type) {
        const auto inner = resolve(type);
        return std::holds_alternative<TypeVar>(inner->kind) ? std::string("_")
                                                            : ownTargetKey(inner);
    };
    if (const auto* list = std::get_if<ListType>(&resolved->kind)) {
        return "[" + part(list->element) + "]";
    }
    if (const auto* optional = std::get_if<OptionalType>(&resolved->kind)) {
        return part(optional->inner) + "?";
    }
    if (const auto* map = std::get_if<MapType>(&resolved->kind)) {
        return "{" + part(map->key) + ": " + part(map->value) + "}";
    }
    return makeTargetKey(resolved);
}

// A function's key for overriding: its name and its parameters past the receiver.
auto TypeChecker::ownFunctionKey(const ast::FunctionDef& function) -> std::string {
    return function.name + "/" +
           std::to_string(function.clauses.empty() ? 0 : function.clauses[0].params.size());
}

// What a `make` block defines for its target, resolved where the block is
// written (its module and its imports), so a trait default the type defines
// in another block is not inherited by this one.
auto TypeChecker::noteOwnFunctions(const ast::MakeDef& def, const std::string& modulePath) -> void {
    if (!def.target) {
        return;
    }
    const auto previousModulePath = m_currentModulePath;
    auto previousImports = m_declarationImports;
    m_currentModulePath = modulePath;
    if (auto imports = m_makeImports.find(&def); imports != m_makeImports.end()) {
        m_declarationImports = imports->second;
    }
    std::unordered_map<std::string, TypePtr> targetVars;
    const bool reporting = m_reportUnknownTypes;
    m_reportUnknownTypes = false;
    const auto key = ownTargetKey(resolveTypeExpr(*def.target, targetVars));
    m_reportUnknownTypes = reporting;
    m_currentModulePath = previousModulePath;
    m_declarationImports = std::move(previousImports);
    auto& own = m_ownFunctionsByTarget[key];
    for (const auto& item : def.body) {
        if (const auto* function = std::get_if<std::unique_ptr<ast::FunctionDef>>(&item)) {
            if (*function) {
                own.insert(ownFunctionKey(**function));
            }
        } else if (const auto* visibility =
                       std::get_if<std::unique_ptr<ast::VisibilityBlock>>(&item);
                   visibility && *visibility) {
            for (const auto& visible : (*visibility)->items) {
                if (const auto* inner = std::get_if<std::unique_ptr<ast::FunctionDef>>(&visible)) {
                    if (*inner) {
                        own.insert(ownFunctionKey(**inner));
                    }
                }
            }
        }
    }
}

auto TypeChecker::recordFieldType(
    const std::string& record,
    const std::string& field,
    const std::vector<std::string>& typeParams) const -> TypePtr {
    std::vector<TypePtr> named;
    for (const auto& param : typeParams) {
        named.push_back(Type::named(param));
    }
    return substituteInterfaceGenerics(recordFieldType(record, field), named);
}

} // namespace kex::semantic

namespace kex::semantic {

auto TypeChecker::conformanceKeys(const ast::MakeDef& def, const std::string& typeName)
    -> std::vector<std::string> {
    // One instantiation (`Range<Integer>`), when every argument is concrete.
    const auto instance = [&](const ast::TypeExpr& target) -> std::string {
        const auto* generic = std::get_if<ast::GenericType>(&target.kind);
        if (!generic || generic->args.empty()) {
            return {};
        }
        for (const auto& arg : generic->args) {
            const auto* name = arg ? std::get_if<ast::TypeName>(&arg->kind) : nullptr;
            // A type variable (`Range<A>`): every instantiation conforms.
            if (!name || (name->parts.size() == 1 && name->parts[0].size() == 1)) {
                return {};
            }
        }
        std::unordered_map<std::string, TypePtr> genericVars;
        const auto resolved = resolveTypeExpr(target, genericVars);
        const auto* named = resolved ? std::get_if<NamedType>(&resolved->kind) : nullptr;
        return named && !named->typeArgs.empty() ? typeToString(resolved) : std::string{};
    };
    if (!def.target) {
        return {};
    }
    // `make Range<Integer> | Range<Char>`: each instantiation conforms.
    if (std::holds_alternative<ast::UnionType>(def.target->kind)) {
        std::vector<std::string> keys;
        std::vector<const ast::TypeExpr*> pending{def.target.get()};
        while (!pending.empty()) {
            const auto* member = pending.back();
            pending.pop_back();
            if (const auto* uni = member ? std::get_if<ast::UnionType>(&member->kind) : nullptr) {
                pending.push_back(uni->right.get());
                pending.push_back(uni->left.get());
                continue;
            }
            auto key = member ? instance(*member) : std::string{};
            if (key.empty()) {
                return typeName.empty() ? std::vector<std::string>{}
                                        : std::vector<std::string>{typeName};
            }
            keys.push_back(std::move(key));
        }
        return keys;
    }
    if (auto key = instance(*def.target); !key.empty()) {
        return {key};
    }
    return typeName.empty() ? std::vector<std::string>{} : std::vector<std::string>{typeName};
}

} // namespace kex::semantic

namespace kex::semantic {

auto TypeChecker::makeReceiverBounds(const ast::MakeDef& def)
    -> std::vector<std::pair<std::size_t, std::string>> {
    auto bounds = ast::makeTypeArgBounds(def);
    static const std::vector<ImportSelection> kNoImports;
    const auto imports = m_makeImports.find(&def);
    for (auto& [_, trait] : bounds) {
        trait = resolveTraitReference(
            trait, m_currentModulePath,
            imports == m_makeImports.end() ? &kNoImports : &imports->second);
    }
    return bounds;
}

auto TypeChecker::unorderedPair(const TypePtr& left, const TypePtr& right)
    -> std::optional<std::pair<TypePtr, TypePtr>> {
    if (containsOpenType(left) || containsOpenType(right)) {
        return std::nullopt;
    }
    // A plain number orders with any `Numeric` type's value, which `<` lifts
    // into that type (`half < 1`, kexhq/kex#1412).
    const auto liftable = [&](const TypePtr& number, const TypePtr& into) {
        return m_traits.satisfies(number, kex::names::kNumberTrait) &&
               m_traits.satisfies(into, kex::names::kNumericTrait);
    };
    const auto ordered = [&](const TypePtr& a, const TypePtr& b) {
        return (isNumericType(a) && isNumericType(b)) || liftable(a, b) || liftable(b, a) ||
               argMatchesParam(a, b) || argMatchesParam(b, a);
    };
    if (!ordered(left, right)) {
        return std::pair{left, right};
    }
    const auto membersOf = [](const TypePtr& type) {
        const auto* members = std::get_if<UnionType>(&type->kind);
        return members ? members->members : std::vector<TypePtr>{type};
    };
    for (const auto& a : membersOf(left)) {
        for (const auto& b : membersOf(right)) {
            if (!ordered(a, b)) {
                return std::pair{a, b};
            }
        }
    }

    return std::nullopt;
}

auto TypeChecker::unorderedElements(const Signature& signature, const TypePtr& receiver)
    -> std::optional<std::pair<TypePtr, TypePtr>> {
    const bool ordering = std::any_of(
        signature.receiverBounds.begin(), signature.receiverBounds.end(),
        [](const auto& bound) { return bound.second == names::kComparableTrait; });
    if (!ordering || !receiver) {
        return std::nullopt;
    }
    const auto resolved = resolve(receiver);
    const auto* list = std::get_if<ListType>(&resolved->kind);
    if (!list || !list->element) {
        return std::nullopt;
    }
    const auto element = resolve(list->element);
    if (!std::holds_alternative<UnionType>(element->kind)) {
        return std::nullopt;
    }

    return unorderedPair(element, element);
}

auto TypeChecker::unmetReceiverBound(const Signature& signature, const TypePtr& receiver)
    -> std::optional<std::pair<TypePtr, std::string>> {
    if (signature.receiverBounds.empty() || !receiver) {
        return std::nullopt;
    }
    const auto resolved = resolve(receiver);
    // A list's element is its one type argument (`make X is Comparable =>
    // [X]`, kexhq/kex#848).
    std::vector<TypePtr> typeArgs;
    if (const auto* list = std::get_if<ListType>(&resolved->kind)) {
        typeArgs.push_back(list->element);
    } else if (const auto* named = std::get_if<NamedType>(&resolved->kind)) {
        typeArgs = named->typeArgs;
    } else {
        return std::nullopt;
    }
    for (const auto& [index, trait] : signature.receiverBounds) {
        if (index >= typeArgs.size() || !typeArgs[index]) {
            continue;
        }
        const auto argument = resolve(typeArgs[index]);
        // Not yet known: the call cannot be judged here.
        if (!isConcreteValue(argument)) {
            continue;
        }
        if (!satisfiesTrait(argument, trait)) {
            return std::pair{argument, trait};
        }
    }
    return std::nullopt;
}

} // namespace kex::semantic

namespace kex::semantic {

auto TypeChecker::registerConformance(
    const ast::MakeDef& def, const std::string& key, const std::string& traitName) -> void {
    if (auto bounds = makeReceiverBounds(def); !bounds.empty()) {
        m_traits.registerConditionalImplementation(key, traitName, std::move(bounds));
        return;
    }
    m_traits.registerImplementation(key, traitName);
}

} // namespace kex::semantic

namespace kex::semantic {

auto TypeChecker::collectTypeBounds(const ast::Program& program) -> void {
    m_typeNodeBounds.clear();
    m_makeTargetNodes.clear();
    m_constructorHoles.clear();
    using Bounds = std::vector<std::pair<std::string, ast::TypeName>>;
    m_boundTraitSites.clear();
    // Where each bound's trait is written, with what it resolves to.
    const auto recordSites = [&](const Bounds& bounds, const std::vector<SourceLocation>& at) {
        for (std::size_t i = 0; i < bounds.size() && i < at.size(); ++i) {
            m_boundTraitSites.emplace_back(
                at[i],
                resolveTraitReference(bounds[i].second.dotted(), m_currentModulePath, nullptr));
        }
    };
    // Each node of `types` that names a variable `bounds` bounds.
    const auto recordAll = [&](const Bounds& bounds,
                               const std::vector<const ast::TypeExpr*>& types) {
        if (bounds.empty()) {
            return;
        }
        std::unordered_map<std::string, std::vector<std::string>> traits;
        for (const auto& [variable, trait] : bounds) {
            // What it builds on comes with the trait: `M is Monad` has Functor's
            // `map` among Monad's own requirements (implyRequiredTraits).
            traits[variable].push_back(
                resolveTraitReference(trait.dotted(), m_currentModulePath, nullptr));
        }
        const auto record = [&](const ast::TypeExpr& node) {
            std::string letter;
            if (const auto* name = std::get_if<ast::TypeName>(&node.kind);
                name && name->parts.size() == 1) {
                letter = name->parts[0];
            } else if (const auto* var = std::get_if<ast::GenericVar>(&node.kind)) {
                letter = var->name;
            } else if (const auto* applied = std::get_if<ast::GenericType>(&node.kind);
                       applied && applied->name.parts.size() == 1) {
                letter = applied->name.parts[0]; // `F<Integer>` under `F is Functor`
            }
            if (const auto found = traits.find(letter); found != traits.end()) {
                m_typeNodeBounds[&node] = found->second;
            }
        };
        for (const auto* type : types) {
            if (type) {
                ast::forEachTypeExpr(*type, record);
            }
        }
    };
    ast::forEachFunction(program, [&](const ast::FunctionDef& function) {
        for (const auto& clause : function.clauses) {
            std::vector<const ast::TypeExpr*> types;
            for (const auto& param : clause.params) {
                if (param.type && *param.type) {
                    types.push_back(param.type->get());
                }
            }
            if (clause.returnAnnotation && *clause.returnAnnotation) {
                types.push_back(clause.returnAnnotation->get());
            }
            recordAll(clause.typeParamBounds, types);
            recordSites(clause.typeParamBounds, clause.typeParamBoundLocations);
        }
    });
    ast::forEachDeclared<ast::TypeAnnotation>(program, [&](const ast::TypeAnnotation& annotation) {
        recordAll(annotation.typeParamBounds, {annotation.type.get()});
        recordSites(annotation.typeParamBounds, annotation.typeParamBoundLocations);
    });
    ast::forEachDeclared<ast::MakeDef>(program, [&](const ast::MakeDef& make) {
        recordSites(make.typeParamBounds, make.typeParamBoundLocations);
        if (make.target) {
            m_makeTargetNodes.insert(make.target.get());
        }
        // The positions a type lambda leaves open: `make Tagged<_, E>`, {0}.
        if (const auto holes = ast::makeTypeLambdaHoles(make); !holes.empty()) {
            const auto written = std::get<ast::GenericType>(make.target->kind).name.dotted();
            m_constructorHoles[written] = holes;
            m_constructorHoles[resolveRecordName(written)] = holes;
        }
    });
}

auto TypeChecker::boundedPlaceholder(const ast::TypeExpr& node, const std::string& letter)
    -> TypePtr {
    const auto found = m_typeNodeBounds.find(&node);
    if (found == m_typeNodeBounds.end()) {
        return freshTypeVar();
    }
    std::vector<TypePtr> bounds;
    for (const auto& trait : found->second) {
        bounds.push_back(Type::constrained(letter, trait));
        m_letterPlaceholders.insert(bounds.back().get());
    }
    return bounds.size() == 1 ? bounds.front() : Type::intersection(std::move(bounds));
}

auto TypeChecker::checkBareConstructorLetter(
    const ast::TypeExpr& node, const std::string& letter, const TypePtr& placeholder) -> void {
    std::vector<TypePtr> bounds{placeholder};
    if (const auto* both = std::get_if<IntersectionType>(&placeholder->kind)) {
        bounds = both->members;
    }
    for (const auto& bound : bounds) {
        const auto* constrained = std::get_if<ConstrainedType>(&bound->kind);
        if (!constrained) {
            continue;
        }
        const auto* trait = m_traits.get(constrained->traitName);
        if (trait && !trait->paramKinds.empty() && trait->paramKinds[0] > 0) {
            reportTypeArgumentCount(node, letter, trait->paramKinds[0], 0);
            return;
        }
    }
}

} // namespace kex::semantic

namespace kex::semantic {

auto TypeChecker::reportTypeArgumentCount(
    const ast::TypeExpr& at, const std::string& name, std::size_t declared, std::size_t given)
    -> void {
    if (!m_diagnostics) {
        return;
    }
    const auto code = declared == 1 ? diag::Code::TypeArgumentCountOne
                      : given == 1  ? diag::Code::TypeArgumentCountOneGiven
                                    : diag::Code::TypeArgumentCount;
    errorOnce(
        code, at.location,
        {{"name", name}, {"count", std::to_string(declared)}, {"given", std::to_string(given)}});
}

auto TypeChecker::errorOnce(diag::Code code, const SourceLocation& at, diag::Args slots) -> void {
    if (!m_diagnostics) {
        return;
    }
    const auto message = diag::render(code, slots);
    // Once, though an annotation is resolved by several passes.
    const bool reported =
        std::any_of(m_diagnostics->begin(), m_diagnostics->end(), [&](const Diagnostic& d) {
            return d.message == message && d.location.line == at.line &&
                   d.location.column == at.column && d.location.file == at.file;
        });
    if (!reported) {
        error(code, at, std::move(slots));
    }
}

auto TypeChecker::checkImplementingKind(
    const ast::MakeDef& def, const TraitDef& trait, const std::string& written) -> void {
    const std::size_t kind = trait.paramKinds.empty() ? 0 : trait.paramKinds[0];
    if (kind == 0 || !def.target) {
        return;
    }
    std::unordered_map<std::string, TypePtr> vars;
    const bool reporting = std::exchange(m_reportUnknownTypes, false);
    const auto target = resolveTypeExpr(*def.target, vars);
    m_reportUnknownTypes = reporting;
    auto application = applicationOf(target);
    // A type written bare (`make Point`, `make Pair`) is applied to nothing.
    if (const auto* named = std::get_if<NamedType>(&target->kind);
        !application && named && named->typeArgs.empty() && named->variant.empty()) {
        application = Application{target, {}};
    }
    if (!application) {
        return;
    }
    // `make Box` written bare is every `Box<…>`: all its arguments are open.
    std::size_t arity = application->args.size();
    const bool bare = application->args.empty();
    if (bare) {
        const auto* named = std::get_if<NamedType>(&application->head->kind);
        if (!named) {
            return;
        }
        bool known = false;
        if (const auto local = m_declaredTypeArity.find(named->name);
            local != m_declaredTypeArity.end()) {
            arity = local->second;
            known = true;
        } else if (m_importedInterfaces) {
            if (const auto imported = m_importedInterfaces->typeArities.find(named->name);
                imported != m_importedInterfaces->typeArities.end()) {
                arity = imported->second;
                known = true;
            }
        }
        if (!known) {
            return;
        }
    }
    const auto shown = typeToString(target);
    if (arity < kind) {
        errorOnce(
            diag::Code::ImplementingKindTooFew, def.target->location,
            {{"target", shown},
             {"arity", std::to_string(arity)},
             {"trait", written},
             {"kind", std::to_string(kind)}});
        return;
    }
    // Which arguments vary: the `_` holes where it writes any (`Result<_,
    // E>`), else its letters (`Optional<X>`), else, written bare, all of them.
    std::size_t holes = 0;
    if (const auto* generic = std::get_if<ast::GenericType>(&def.target->kind)) {
        for (const auto& arg : generic->args) {
            const auto* hole = arg ? std::get_if<ast::TypeName>(&arg->kind) : nullptr;
            if (hole && hole->parts.size() == 1 && hole->parts[0] == names::kTypeHole) {
                ++holes;
            }
        }
    }
    std::size_t letters = 0;
    for (const auto& arg : application->args) {
        if (std::holds_alternative<TypeVar>(resolve(arg)->kind)) {
            ++letters;
        }
    }
    const std::size_t open = holes > 0 ? holes : bare ? arity : letters;
    if (open != kind) {
        errorOnce(
            diag::Code::ImplementingKindUnclear, def.target->location,
            {{"trait", written},
             {"kind", std::to_string(kind)},
             {"target", shown},
             {"open", std::to_string(open)}});
    }
}

} // namespace kex::semantic

namespace kex::semantic {

auto TypeChecker::reshapedApplication(Application application, std::size_t arity) const
    -> Application {
    const auto* head = application.head ? std::get_if<NamedType>(&application.head->kind) : nullptr;
    if (!head || application.args.size() <= arity) {
        return application;
    }
    auto holes = m_constructorHoles.find(head->name);
    if (holes == m_constructorHoles.end()) {
        holes = m_importedConstructorHoles.find(head->name);
        if (holes == m_importedConstructorHoles.end()) {
            return application;
        }
    }
    if (holes->second.size() != arity) {
        return application;
    }
    std::vector<TypePtr> kept = application.args;
    std::vector<TypePtr> open;
    for (const auto position : holes->second) {
        if (position < kept.size()) {
            open.push_back(kept[position]);
            kept[position] = Type::hole();
        }
    }
    return {Type::named(head->name, std::move(kept)), std::move(open)};
}

} // namespace kex::semantic

namespace kex::semantic {

auto TypeChecker::boundTypeCall(const TypePtr& variable, const ast::DotCall& call) -> TypePtr {
    const auto placeholder = resolve(variable);
    std::vector<std::string> traits;
    if (const auto* bound = std::get_if<ConstrainedType>(&placeholder->kind)) {
        traits.push_back(bound->traitName);
    } else if (const auto* both = std::get_if<IntersectionType>(&placeholder->kind)) {
        for (const auto& member : both->members) {
            if (const auto* bound = std::get_if<ConstrainedType>(&resolve(member)->kind)) {
                traits.push_back(bound->traitName);
            }
        }
    }
    for (const auto& name : traits) {
        const auto* trait = m_traits.get(name);
        if (!trait) {
            continue;
        }
        for (const auto& required : trait->requiredFunctions) {
            // A requirement that writes its receiver (`into : F<A> -> ...`) is
            // called on a value, never on the type (letterReceiverCall).
            if (required.name != call.name || required.params.size() != call.args.size() ||
                implicitReceivers(required) == 0) {
                continue;
            }
            // The requirement's `This` is the variable itself: `identity :> This`
            // answers an A. In a trait over constructors, the trait's parameter
            // applied is the variable applied: `wrap : A -> F<A>` through `M`
            // answers an `M<A>`.
            std::function<TypePtr(const TypePtr&)> applyVariable =
                [&](const TypePtr& type) -> TypePtr {
                if (!type) {
                    return type;
                }
                const auto mapped = mapTypeChildren(type, applyVariable);
                if (const auto* app = std::get_if<TypeApp>(&mapped->kind);
                    app && !trait->paramKinds.empty() && trait->paramKinds[0] > 0 &&
                    std::holds_alternative<TypeVar>(resolve(app->head)->kind)) {
                    return Type::app(variable, app->args);
                }
                return mapped;
            };
            // The requirement's own letters are this call's: `wrap : A -> F<A>`
            // given an Integer answers an `M<Integer>`, which the body's return
            // type and the step of an `into` are then held to.
            std::unordered_map<int, TypePtr> fresh;
            std::function<TypePtr(const TypePtr&)> instantiate =
                [&](const TypePtr& type) -> TypePtr {
                if (!type) {
                    return type;
                }
                // A local trait's letters are inference variables, not
                // generic letters: each is still the call's own.
                if (const auto* var = std::get_if<TypeVar>(&resolve(type)->kind)) {
                    auto [found, inserted] = fresh.try_emplace(var->id, nullptr);
                    if (inserted) {
                        found->second = freshTypeVar();
                    }
                    return found->second;
                }
                return mapTypeChildren(type, instantiate);
            };
            const auto shaped = [&](const TypePtr& type) {
                return instantiate(applyVariable(substituteThis(type, variable)));
            };
            // unify leaves a variable unbound against a type holding a generic
            // letter, so a callee's letters don't leak out of its call. The
            // letters reaching here are the body's own (`x: T` in
            // `M.wrap(x)`), fixed throughout it, so the call's own variables
            // take them: `M.wrap(x)` answers an `M<T>`, not an `M<?>` that
            // any return type would accept.
            std::function<void(const TypePtr&, const TypePtr&)> bindCallLetters =
                [&](const TypePtr& param, const TypePtr& given) {
                    const auto wanted = resolve(param);
                    const auto actual = resolve(given);
                    if (const auto* var = std::get_if<TypeVar>(&wanted->kind)) {
                        const bool own = std::ranges::any_of(fresh, [&](const auto& entry) {
                            const auto* mine = std::get_if<TypeVar>(&entry.second->kind);
                            return mine && mine->id == var->id;
                        });
                        if (own && wanted != actual && !anyType(actual, [](const TypePtr& part) {
                                return std::holds_alternative<UnknownType>(part->kind) ||
                                       std::holds_alternative<TypeVar>(part->kind);
                            })) {
                            unifyVar(var->id, actual);
                        }
                        return;
                    }
                    if (wanted->kind.index() != actual->kind.index() ||
                        std::holds_alternative<UnionType>(wanted->kind) ||
                        std::holds_alternative<IntersectionType>(wanted->kind)) {
                        return;
                    }
                    std::vector<TypePtr> expected;
                    std::vector<TypePtr> passed;
                    forEachTypeChild(
                        wanted, [&](const TypePtr& child) { expected.push_back(child); });
                    forEachTypeChild(
                        actual, [&](const TypePtr& child) { passed.push_back(child); });
                    if (expected.size() == passed.size()) {
                        for (std::size_t i = 0; i < expected.size(); ++i) {
                            bindCallLetters(expected[i], passed[i]);
                        }
                    }
                };
            for (std::size_t i = 0; i < call.args.size(); ++i) {
                if (!call.args[i]) {
                    continue;
                }
                const auto param = shaped(required.params[i]);
                const auto given = inferExpr(*call.args[i]);
                if (argMatchesParam(given, param)) {
                    unify(param, given, /*bindRight=*/false);
                    bindCallLetters(param, given);
                } else {
                    typeMismatch(call.args[i]->location, resolvedThroughout(param), given);
                }
            }
            return resolvedThroughout(shaped(required.result));
        }
    }
    return nullptr;
}

auto TypeChecker::letterReceiverCall(
    const ast::Expr& expr, const ast::DotCall& call, const TypePtr& letter) -> TypePtr {
    // The values passed, the receiver first and a trailing block last:
    // `M.into(m) { |x| ... }` is `m.into { |x| ... }`.
    std::vector<const ast::Expr*> values;
    for (const auto& arg : call.args) {
        values.push_back(arg.get());
    }
    if (call.block) {
        values.push_back(call.block->get());
    }
    if (values.empty() || std::find(values.begin(), values.end(), nullptr) != values.end() ||
        !call.namedArgs.empty() || call.mutating) {
        return nullptr;
    }
    // The bound traits' requirement that takes a receiver and the rest of the
    // arguments: `combine :> This -> This` for `T.combine(a, b)`.
    const auto placeholder = resolve(letter);
    std::vector<std::string> traits;
    if (const auto* bound = std::get_if<ConstrainedType>(&placeholder->kind)) {
        traits.push_back(bound->traitName);
    } else if (const auto* both = std::get_if<IntersectionType>(&placeholder->kind)) {
        for (const auto& member : both->members) {
            if (const auto* bound = std::get_if<ConstrainedType>(&resolve(member)->kind)) {
                traits.push_back(bound->traitName);
            }
        }
    }
    const bool required = std::any_of(traits.begin(), traits.end(), [&](const std::string& name) {
        const auto* trait = m_traits.get(name);
        return trait && std::any_of(
                            trait->requiredFunctions.begin(), trait->requiredFunctions.end(),
                            [&](const Signature& r) {
                                return r.name == call.name && requirementArity(r) == values.size();
                            });
    });
    if (!required) {
        return nullptr;
    }
    std::vector<TypePtr> argTypes;
    for (const auto* value : values) {
        argTypes.push_back(inferExpr(*value));
    }
    // The receiver is a value of the letter's type, whose implementation the
    // call goes through: `T.combine(1, 2)` would dispatch on the Integer.
    if (std::holds_alternative<TypeVar>(resolve(argTypes.front())->kind)) {
        unify(argTypes.front(), letter);
    }
    // A T, or for a trait over constructors an M applied (`m: M<Integer>`).
    const auto receiver = resolve(argTypes.front());
    const auto* applied = std::get_if<TypeApp>(&receiver->kind);
    if (!typesEqual(receiver, placeholder) &&
        !(applied && typesEqual(resolve(applied->head), placeholder))) {
        typeMismatch(values.front()->location, placeholder, resolve(argTypes.front()));
        return Type::unknown();
    }
    return decideCallOnFirstValue(expr, call.name, values, argTypes);
}

auto TypeChecker::decideCallOnFirstValue(
    const ast::Expr& expr,
    const std::string& functionName,
    const std::vector<const ast::Expr*>& values,
    const std::vector<TypePtr>& argTypes) -> TypePtr {
    constexpr const char* kSelf = "__letterSelf";
    constexpr const char* kArgument = "__letterArg";
    const auto name = [&](const ast::Expr& at, std::string written) {
        auto identifier = std::make_unique<ast::Expr>();
        identifier->location = at.location;
        identifier->kind = ast::Identifier{std::move(written)};
        return identifier;
    };
    ast::DotCall dotCall;
    dotCall.receiver = name(*values.front(), kSelf);
    dotCall.name = functionName;
    dotCall.parenthesized = true;
    for (std::size_t i = 1; i < values.size(); ++i) {
        dotCall.args.push_back(name(*values[i], kArgument + std::to_string(i)));
    }
    auto decided = std::make_unique<ast::Expr>();
    decided->location = expr.location;
    decided->kind = std::move(dotCall);
    // A function the receiver has none of is reported later, with the
    // program's other unresolved names (`List.foldLeft(xs, ...)`, a private
    // intrinsic): it is no error here, so it is counted apart.
    const auto unresolvedBefore = m_unresolvedFunctions.size();
    // Checked aside, as a capture's call is (decideCaptureAsOwnerCall), its
    // errors then reported as the call's own.
    std::vector<Diagnostic> aside;
    auto* reported = m_diagnostics;
    m_diagnostics = &aside;
    pushScope();
    defineVar(kSelf, argTypes.front());
    for (std::size_t i = 1; i < argTypes.size(); ++i) {
        defineVar(kArgument + std::to_string(i), argTypes[i]);
    }
    const auto result = inferExpr(*decided);
    popScope();
    m_diagnostics = reported;
    const bool clean = m_unresolvedFunctions.size() == unresolvedBefore &&
                       std::none_of(aside.begin(), aside.end(), [](const Diagnostic& diagnostic) {
                           return diagnostic.level == Diagnostic::Level::Error;
                       });
    if (!clean) {
        for (auto& diagnostic : aside) {
            m_diagnostics->push_back(std::move(diagnostic));
        }
        m_letterReceiverCallNodes.push_back(std::move(decided));
        return Type::unknown();
    }
    m_letterReceiverCalls[&expr] = decided.get();
    m_letterReceiverCallNodes.push_back(std::move(decided));
    return result;
}

} // namespace kex::semantic

namespace kex::semantic {

// Which functions need their bounded types passed, and what each call of one
// passes (§12 step 7). A function needs them when a clause body calls through
// a letter (`A.identity`), or hands its letter on to a function that does.
// Each call's types come from matching the callee's written parameter types
// against the argument types: `xs: [A]` given a `[Purse]` makes A a Purse.
auto TypeChecker::recordTypeArguments(const ast::Program& program) -> void {
    m_typeParameters.clear();
    m_typeArguments.clear();
    m_functionTypeArguments.clear();
    std::unordered_map<const ast::FunctionClause*, const ast::FunctionDef*> defOf;
    std::unordered_map<const ast::FunctionDef*, std::vector<std::string>> letters;
    std::unordered_map<std::string, const ast::FunctionDef*> byName;
    std::unordered_set<std::string> namedTwice;
    std::vector<const ast::FunctionDef*> functions;
    ast::forEachFunction(program, [&](const ast::FunctionDef& def) {
        functions.push_back(&def);
        if (!byName.emplace(def.name, &def).second) {
            namedTwice.insert(def.name);
        }
        for (const auto& clause : def.clauses) {
            defOf[&clause] = &def;
        }
        if (!def.clauses.empty()) {
            auto& mine = letters[&def];
            // Written on the clause, or on the signature line above it.
            const auto& clause = def.clauses.front();
            const auto& bounds = clause.typeParamBounds.empty() && clause.signature
                                     ? clause.signature->typeParamBounds
                                     : clause.typeParamBounds;
            for (const auto& [letter, _] : bounds) {
                if (std::find(mine.begin(), mine.end(), letter) == mine.end()) {
                    mine.push_back(letter);
                }
            }
        }
    });

    for (const auto& name : namedTwice) {
        byName.erase(name);
    }
    struct Call {
        const ast::Expr* expr;
        const ast::FunctionDef* callee;
        const ast::FunctionDef* caller;
    };
    std::vector<Call> calls;
    struct ImportedCall {
        const ast::Expr* expr;
        const Signature* callee;
        const ast::FunctionDef* caller;
    };
    std::vector<ImportedCall> importedCalls;
    std::unordered_set<const ast::FunctionDef*> needs;
    // Every function's body, and `main`'s (a caller with no letters of its own).
    const auto scan = [&](const ast::FunctionDef* def, const std::vector<ast::ExprPtr>& body) {
        std::function<void(const ast::Expr&)> visit = [&](const ast::Expr& e) {
            if (def && m_typeVariableReceivers.contains(&e)) {
                needs.insert(def);
            }
            // ...and so does a capture of one, `~M.wrap`, through the call it
            // stands for (kexhq/kex#902).
            if (const auto capture = m_captureCalls.find(&e);
                def && capture != m_captureCalls.end() &&
                m_typeVariableReceivers.contains(capture->second)) {
                needs.insert(def);
            }
            if (const auto selected = m_selectedCallSignatures.find(&e);
                selected != m_selectedCallSignatures.end()) {
                const ast::FunctionDef* callee = nullptr;
                if (const auto byClause = defOf.find(selected->second.clause);
                    selected->second.clause && byClause != defOf.end()) {
                    callee = byClause->second;
                } else if (const auto named = byName.find(selected->second.name);
                           named != byName.end()) {
                    // A plain function call keeps no clause: the bounded function of
                    // that name, when it is the only one.
                    callee = named->second;
                }
                if (callee && !letters[callee].empty()) {
                    calls.push_back({&e, callee, def});
                } else if (!callee && !selected->second.typeParameters.empty()) {
                    // A function of another unit, known by its interface.
                    importedCalls.push_back({&e, &selected->second, def});
                }
            }
            ast::forEachChild(e, [&](const ast::ExprPtr& child) {
                if (child) {
                    visit(*child);
                }
            });
        };
        for (const auto& expr : body) {
            if (expr) {
                visit(*expr);
            }
        }
    };
    for (const auto* def : functions) {
        for (const auto& clause : def->clauses) {
            scan(def, clause.body);
        }
    }
    for (const auto& item : program.items) {
        if (const auto* main = std::get_if<std::unique_ptr<ast::MainBlock>>(&item); main && *main) {
            scan(nullptr, (*main)->body);
        }
    }

    // The argument expressions of a call, in parameter order. A module written
    // as the receiver (`Folds.total(xs)`) is none: there the arguments alone
    // fill the parameters.
    const auto argumentsOf = [](const ast::Expr& call, std::size_t parameters) {
        std::vector<const ast::Expr*> args;
        if (const auto* function = std::get_if<ast::FunctionCall>(&call.kind)) {
            for (const auto& arg : function->args) {
                args.push_back(arg.get());
            }
            if (function->block && *function->block) {
                args.push_back(function->block->get());
            }
        } else if (const auto* dotCall = std::get_if<ast::DotCall>(&call.kind)) {
            const auto given = dotCall->args.size() + (dotCall->block && *dotCall->block ? 1 : 0);
            if (given < parameters) {
                args.push_back(dotCall->receiver.get());
            }
            for (const auto& arg : dotCall->args) {
                args.push_back(arg.get());
            }
            if (dotCall->block && *dotCall->block) {
                args.push_back(dotCall->block->get());
            }
        }
        return args;
    };
    // What each letter is at one call.
    const auto argumentsAt = [&](const Call& call) {
        std::unordered_map<std::string, TypePtr> found;
        const auto& wanted = letters[call.callee];
        const std::function<void(const ast::TypeExpr&, const TypePtr&)> match =
            [&](const ast::TypeExpr& written, const TypePtr& given) {
                if (!given) {
                    return;
                }
                const auto actual = resolve(given);
                if (const auto* name = std::get_if<ast::TypeName>(&written.kind);
                    name && name->parts.size() == 1 &&
                    std::find(wanted.begin(), wanted.end(), name->parts[0]) != wanted.end()) {
                    found.try_emplace(name->parts[0], actual);
                } else if (const auto* list = std::get_if<ast::ListType>(&written.kind)) {
                    if (const auto* elements = std::get_if<ListType>(&actual->kind);
                        list->element) {
                        if (elements) {
                            match(*list->element, elements->element);
                        }
                    }
                } else if (const auto* optional = std::get_if<ast::OptionalType>(&written.kind)) {
                    if (const auto* inner = std::get_if<OptionalType>(&actual->kind);
                        inner && optional->inner) {
                        match(*optional->inner, inner->inner);
                    }
                } else if (const auto* function = std::get_if<ast::FunctionType>(&written.kind)) {
                    // `f: A -> F<B>` given a block answering a Result: F is Result.
                    if (const auto* given = std::get_if<FuncType>(&actual->kind)) {
                        if (function->param && given->params.size() == 1) {
                            match(*function->param, given->params.front());
                        }
                        if (function->result) {
                            match(*function->result, given->result);
                        }
                    }
                } else if (const auto* generic = std::get_if<ast::GenericType>(&written.kind)) {
                    const auto applied = applicationOf(actual);
                    // `xs: M<Integer>` given a `Crate<Integer>`: the letter is the
                    // constructor, Crate.
                    if (applied && generic->name.parts.size() == 1 &&
                        std::find(wanted.begin(), wanted.end(), generic->name.parts[0]) !=
                            wanted.end()) {
                        found.try_emplace(generic->name.parts[0], resolve(applied->head));
                    }
                    if (applied && applied->args.size() == generic->args.size()) {
                        for (std::size_t i = 0; i < generic->args.size(); ++i) {
                            if (generic->args[i]) {
                                match(*generic->args[i], applied->args[i]);
                            }
                        }
                    }
                }
            };
        const auto& params = call.callee->clauses.front().params;
        const auto args = argumentsOf(*call.expr, params.size());
        for (std::size_t i = 0; i < params.size() && i < args.size(); ++i) {
            if (const auto* written = dispatchParamType(params[i]); written && args[i]) {
                match(*written, typeOf(args[i]));
            }
        }
        // And what the call answers, for a letter only the result and a block
        // say: `traverse(xs) { |s| s.to(Integer) }` answers an `[Integer]?`, so
        // its `F<[B]>` is an Optional.
        if (const auto& returns = call.callee->clauses.front().returnAnnotation;
            returns && *returns) {
            match(**returns, typeOf(call.expr));
        } else if (const auto* signature = call.callee->clauses.front().signature) {
            if (const auto* result = signatureResultType(signature->type.get(), params.size())) {
                match(*result, typeOf(call.expr));
            }
        }
        std::vector<TypeArgument> result;
        for (const auto& letter : wanted) {
            TypeArgument argument{letter, nullptr, {}};
            if (const auto it = found.find(letter); it != found.end()) {
                argument.type = it->second;
                // The caller's own letter, handed on.
                if (const auto* bound = std::get_if<ConstrainedType>(&it->second->kind);
                    bound && std::find(
                                 letters[call.caller].begin(), letters[call.caller].end(),
                                 bound->varName) != letters[call.caller].end()) {
                    argument.via = bound->varName;
                }
            }
            result.push_back(std::move(argument));
        }
        return result;
    };
    // A call of another unit's function: its interface's parameter types,
    // where a bounded letter reads back as a bound named by it.
    const auto importedArgumentsAt = [&](const ImportedCall& call) {
        // What the call bound each letter to, as its selection recorded.
        std::unordered_map<std::string, TypePtr> found;
        if (const auto bindings = m_importedTypeBindings.find(call.expr);
            bindings != m_importedTypeBindings.end()) {
            for (const auto& [letter, type] : bindings->second) {
                if (type) {
                    found.emplace(letter, resolve(type));
                }
            }
        }
        const auto& wanted = call.callee->typeParameters;
        std::vector<TypeArgument> passed;
        for (const auto& letter : wanted) {
            TypeArgument argument{letter, nullptr, {}};
            if (const auto it = found.find(letter); it != found.end()) {
                argument.type = it->second;
                if (const auto* bound = std::get_if<ConstrainedType>(&it->second->kind);
                    bound && call.caller &&
                    std::find(
                        letters[call.caller].begin(), letters[call.caller].end(), bound->varName) !=
                        letters[call.caller].end()) {
                    argument.via = bound->varName;
                }
            }
            passed.push_back(std::move(argument));
        }
        return passed;
    };
    const auto handsOnLetter = [](const std::vector<TypeArgument>& arguments) {
        return std::ranges::any_of(
            arguments, [](const TypeArgument& argument) { return !argument.via.empty(); });
    };
    // A letter handed on to another unit's function that needs it: that unit
    // was decided when it was compiled, so once says it.
    for (const auto& call : importedCalls) {
        if (call.caller && handsOnLetter(importedArgumentsAt(call))) {
            needs.insert(call.caller);
        }
    }
    for (bool changed = true; changed;) {
        changed = false;
        for (const auto& call : calls) {
            if (!needs.contains(call.callee) || needs.contains(call.caller)) {
                continue;
            }
            if (handsOnLetter(argumentsAt(call))) {
                needs.insert(call.caller);
                changed = true;
            }
        }
    }
    for (const auto* def : needs) {
        m_typeParameters[def] = letters[def];
    }
    for (const auto& call : calls) {
        if (needs.contains(call.callee)) {
            m_typeArguments[call.expr] = argumentsAt(call);
        }
    }
    for (const auto& call : importedCalls) {
        m_typeArguments[call.expr] = importedArgumentsAt(call);
    }
    for (const auto& [expr, passed] : m_typeArguments) {
        if (const auto* function = std::get_if<ast::DotCall>(&expr->kind)) {
            m_functionTypeArguments[function] = passed;
        }
    }
}

auto TypeChecker::unannotatedFunction(const std::string& name) -> const ast::FunctionDef* {
    if (!m_checkedProgram) {
        return nullptr;
    }
    if (!m_unannotatedFunctionsReady) {
        // A program's own top-level function with no written result and a
        // parameter left unannotated, the only function of its name: what
        // decision 1 checks at each call.
        m_unannotatedFunctionsReady = true;
        // One signature stands for the function, or one for each clause.
        const auto isOnlyFunction = [](const ast::FunctionDef& def,
                                       const std::vector<Signature>& signatures) {
            return signatures.size() == 1 ||
                   std::all_of(
                       signatures.begin(), signatures.end(), [&](const Signature& signature) {
                           return std::any_of(
                               def.clauses.begin(), def.clauses.end(),
                               [&](const auto& clause) { return &clause == signature.clause; });
                       });
        };
        for (const auto& item : m_checkedProgram->items) {
            const auto* owned = std::get_if<std::unique_ptr<ast::FunctionDef>>(&item);
            if (!owned || !*owned) {
                continue;
            }
            const auto& def = **owned;
            const auto signatures = m_userSignatures.find(def.name);
            if (def.clauses.empty() || def.isSlot || signatures == m_userSignatures.end() ||
                !isOnlyFunction(def, signatures->second) ||
                m_scopedDeclaredSignatures.contains("\n" + def.name)) {
                continue;
            }
            const auto arity = def.clauses[0].params.size();
            const bool plain =
                std::all_of(def.clauses.begin(), def.clauses.end(), [&](const auto& clause) {
                    return !clause.returnAnnotation && clause.params.size() == arity &&
                           std::none_of(
                               clause.params.begin(), clause.params.end(),
                               [](const ast::Param& p) { return p.defaultValue.has_value(); });
                });
            const bool open =
                std::any_of(def.clauses.begin(), def.clauses.end(), [](const auto& clause) {
                    return std::any_of(
                        clause.params.begin(), clause.params.end(),
                        [](const ast::Param& p) { return !p.type; });
                });
            if (plain && open) {
                m_unannotatedFunctions.emplace(def.name, &def);
            }
        }
    }
    const auto found = m_unannotatedFunctions.find(name);
    return found == m_unannotatedFunctions.end() ? nullptr : found->second;
}

auto TypeChecker::settledArguments(
    const ast::FunctionDef& def, const std::vector<TypePtr>& argTypes)
    -> std::optional<std::vector<TypePtr>> {
    const auto& params = def.clauses[0].params;
    if (argTypes.size() != params.size()) {
        return std::nullopt;
    }
    // A parameter the first check settled (`x + "s"` makes `x` a String) is
    // checked at the call like a written one; an argument that does not fit
    // it is that check's error, not the body's.
    const auto& signatures = m_userSignatures.at(def.name);
    std::vector<TypePtr> arguments;
    for (std::size_t index = 0; index < argTypes.size(); ++index) {
        auto type = argTypes[index] ? resolve(argTypes[index]) : nullptr;
        if (!type || !isConcreteValue(type) || containsTypeVariable(type) ||
            std::holds_alternative<UnionType>(type->kind)) {
            return std::nullopt;
        }
        const bool fits =
            std::any_of(signatures.begin(), signatures.end(), [&](const Signature& signature) {
                if (index >= signature.params.size()) {
                    return true;
                }
                const auto param = resolve(signature.params[index]);
                return containsOpenType(param) || argMatchesParam(type, param);
            });
        if (!fits) {
            return std::nullopt;
        }
        arguments.push_back(std::move(type));
    }
    return arguments;
}

auto TypeChecker::checkBodyAt(const ast::FunctionDef& def, const std::vector<TypePtr>& arguments)
    -> BodyCheck {
    BodyCheck checked;
    auto copy = ast::clone(def);
    auto* savedDiagnostics = std::exchange(m_diagnostics, &checked.diagnostics);
    std::vector<int> journal;
    auto* savedJournal = std::exchange(m_substJournal, &journal);
    const bool savedRecordsNames = std::exchange(m_recordsNames, false);
    const auto savedClauseVarMark = std::exchange(m_clauseVarMark, m_nextTypeVar);
    const bool savedOpenParameters = std::exchange(m_openParameters, false);
    std::vector<std::pair<SourceLocation, TypePtr>> tries;
    std::vector<std::pair<const ast::Expr*, TypePtr>> returns;
    auto* const savedTries = std::exchange(m_clauseTries, &tries);
    auto* const savedReturns = std::exchange(m_clauseReturns, &returns);
    const int savedTriesDepth = std::exchange(m_clauseTriesDepth, m_blockDepth);
    const int savedTryingDepth = std::exchange(m_tryingBlockDepth, -1);
    // The body is checked where it is written, not where the call is: none
    // of the caller's locals, module or `make` block.
    auto savedScopes = std::exchange(m_scopeStack, {});
    auto savedImportScopes = std::exchange(m_importScopeStack, {});
    auto savedModule = std::exchange(m_currentModulePath, std::string{});
    const bool savedInMake = std::exchange(m_inMakeBlock, false);
    auto savedMakeType = std::exchange(m_currentMakeType, nullptr);
    auto savedRigid = std::exchange(m_rigidVars, {});
    auto savedBodyTypeVars = std::exchange(m_bodyTypeVars, {});
    auto savedImports = m_declarationImports;
    if (const auto imports = m_functionImports.find(&def); imports != m_functionImports.end()) {
        m_declarationImports = imports->second;
    }
    const auto marks = std::make_tuple(
        m_demandedCalls.size(), m_unresolvedFunctions.size(), m_unresolvedFunctionImports.size(),
        m_pendingCaptureCalls.size(), m_patternBindings.size(), m_bindingSites.size(),
        m_scopeContexts.size(), m_typeReferences.size(), m_recordKeys.size(),
        m_clauseCoverageGaps.size());
    const auto patternCalls = m_patternCalls.size();
    const auto conversionCalls = m_conversionCalls.size();

    bool unknownClause = false;
    for (const auto& clause : copy->clauses) {
        // A clause these arguments never reach says nothing of the call.
        bool reached = true;
        for (std::size_t index = 0; index < clause.params.size(); ++index) {
            const auto& pattern = clause.params[index].pattern;
            reached =
                reached && !(pattern && *pattern && neverMatches(**pattern, arguments[index]));
        }
        if (!reached) {
            continue;
        }
        pushScope();
        returns.clear();
        tries.clear();
        std::unordered_map<std::string, TypePtr> genericVars;
        for (std::size_t index = 0; index < clause.params.size(); ++index) {
            const auto& param = clause.params[index];
            const auto type = !param.type || traitParameter(param)
                                  ? arguments[index]
                                  : resolveTypeExpr(**param.type, genericVars);
            if (param.name && *param.name != "_") {
                defineVar(*param.name, type);
            }
            if (param.pattern && *param.pattern) {
                // What is wrong with the pattern itself, the first check said.
                std::vector<Diagnostic> ofPattern;
                auto* const ofBody = std::exchange(m_diagnostics, &ofPattern);
                bindPatternVars(**param.pattern, type);
                m_diagnostics = ofBody;
            }
        }
        const int bodyVarMark = m_nextTypeVar;
        auto bodyType = inferBody(clause.body);
        auto answered =
            resolvedThroughout(joinedReturns(bodyType, clause.body, returns, bodyVarMark));
        if (!clause.rescue && !tries.empty() && !clause.body.empty()) {
            answered = inferredFailingResult(
                def.name, clause.body, tries, answered,
                clause.isCompileTime ? BodyKind::Constant : BodyKind::Function);
        }
        // One clause whose result is not known (a recursive call) leaves the
        // whole result unknown: the others do not speak for it.
        unknownClause = unknownClause || isUndetermined(answered);
        checked.type = checked.type ? joinBranchType(checked.type, answered) : answered;
        popScope();
    }

    if (unknownClause) {
        checked.type = Type::unknown();
    }

    checked.calls.assign(m_demandedCalls.begin() + std::get<0>(marks), m_demandedCalls.end());
    m_demandedCalls.resize(std::get<0>(marks));
    m_patternCalls.resize(patternCalls);
    m_conversionCalls.resize(conversionCalls);
    m_unresolvedFunctions.resize(std::get<1>(marks));
    m_unresolvedFunctionImports.resize(std::get<2>(marks));
    m_pendingCaptureCalls.resize(std::get<3>(marks));
    m_patternBindings.resize(std::get<4>(marks));
    m_bindingSites.resize(std::get<5>(marks));
    m_scopeContexts.resize(std::get<6>(marks));
    m_typeReferences.resize(std::get<7>(marks));
    m_recordKeys.resize(std::get<8>(marks));
    m_clauseCoverageGaps.resize(std::get<9>(marks));
    forgetAnswers(*copy);
    for (const int id : journal) {
        m_subst.erase(id);
    }
    m_declarationImports = std::move(savedImports);
    m_bodyTypeVars = std::move(savedBodyTypeVars);
    m_rigidVars = std::move(savedRigid);
    m_currentMakeType = std::move(savedMakeType);
    m_inMakeBlock = savedInMake;
    m_currentModulePath = std::move(savedModule);
    m_importScopeStack = std::move(savedImportScopes);
    m_scopeStack = std::move(savedScopes);
    m_clauseTries = savedTries;
    m_clauseTriesDepth = savedTriesDepth;
    m_tryingBlockDepth = savedTryingDepth;
    m_clauseReturns = savedReturns;
    m_clauseVarMark = savedClauseVarMark;
    m_openParameters = savedOpenParameters;
    m_recordsNames = savedRecordsNames;
    m_substJournal = savedJournal;
    m_diagnostics = savedDiagnostics;
    m_callChecks.push_back(std::move(copy));
    return checked;
}

auto TypeChecker::traitParameter(const ast::Param& param) const -> bool {
    const auto* written =
        param.type && *param.type ? std::get_if<ast::TypeName>(&(*param.type)->kind) : nullptr;
    return written && written->parts.size() == 1 && m_traits.lookup(written->parts.front());
}

auto TypeChecker::traitResultFunction(const std::string& name) -> const ast::FunctionDef* {
    if (!m_checkedProgram) {
        return nullptr;
    }
    for (const auto& item : m_checkedProgram->items) {
        const auto* owned = std::get_if<std::unique_ptr<ast::FunctionDef>>(&item);
        if (!owned || !*owned || (*owned)->name != name || (*owned)->clauses.size() != 1) {
            continue;
        }
        const auto& clause = (*owned)->clauses.front();
        const auto* result = clause.returnAnnotation && *clause.returnAnnotation
                                 ? std::get_if<ast::TypeName>(&(*clause.returnAnnotation)->kind)
                                 : nullptr;
        if (!result || result->parts.size() != 1 || !m_traits.lookup(result->parts.front())) {
            return nullptr;
        }
        // Several parameters of the result's trait (decision 4, §4.5 rule 7,
        // decided: checked per call). With one, the result is tied to it.
        std::size_t sharing = 0;
        for (const auto& param : clause.params) {
            const auto* written = param.type && *param.type
                                      ? std::get_if<ast::TypeName>(&(*param.type)->kind)
                                      : nullptr;
            if (written && written->dotted() == result->dotted()) {
                ++sharing;
            }
        }
        return sharing > 1 ? owned->get() : nullptr;
    }
    return nullptr;
}

auto TypeChecker::callResultAt(const std::string& name, const std::vector<TypePtr>& argTypes)
    -> TypePtr {
    if (const auto* bare = traitResultFunction(name)) {
        std::vector<TypePtr> arguments;
        std::string key = "\n" + name;
        for (const auto& argument : argTypes) {
            const auto type = argument ? resolve(argument) : nullptr;
            if (!type || !isConcreteValue(type) || containsTypeVariable(type)) {
                return nullptr;
            }
            key += "\n" + typeToString(type);
            arguments.push_back(type);
        }
        if (arguments.size() != bare->clauses.front().params.size()) {
            return nullptr;
        }
        if (const auto known = m_callResults.find(key); known != m_callResults.end()) {
            return known->second;
        }
        if (!m_bodiesInProgress.insert(key).second) {
            return nullptr;
        }
        auto checked = checkBodyAt(*bare, arguments);
        m_bodiesInProgress.erase(key);
        auto result =
            checked.type && isConcreteValue(checked.type) && !containsTypeVariable(checked.type)
                ? checked.type
                : nullptr;
        m_callResults.emplace(std::move(key), result);
        return result;
    }
    const auto* def = unannotatedFunction(name);
    if (!def) {
        return nullptr;
    }
    const auto arguments = settledArguments(*def, argTypes);
    if (!arguments) {
        return nullptr;
    }
    // Several clauses are joined only for arguments known in full: under
    // `n: N`, `n - 1` is any number, and `fact(0) = 1` alone does not make
    // `fact(n - 1)` an Integer.
    if (def->clauses.size() > 1 &&
        (m_openParameters ||
         std::any_of(arguments->begin(), arguments->end(), [&](const TypePtr& argument) {
             return anyType(resolvedThroughout(argument), [](const TypePtr& type) {
                 return std::holds_alternative<ConstrainedType>(type->kind);
             });
         }))) {
        return nullptr;
    }
    std::string key = name;
    for (const auto& argument : *arguments) {
        key += "\n" + typeToString(argument);
    }
    if (const auto known = m_callResults.find(key); known != m_callResults.end()) {
        return known->second;
    }
    // A function reached again while its body is being checked (recursion)
    // has no answer yet; the call keeps the one the signature gives.
    if (!m_bodiesInProgress.insert(key).second) {
        return nullptr;
    }
    auto checked = checkBodyAt(*def, *arguments);
    m_bodiesInProgress.erase(key);
    auto result =
        checked.type && isConcreteValue(checked.type) && !containsTypeVariable(checked.type)
            ? checked.type
            : nullptr;
    m_callResults.emplace(std::move(key), result);
    return result;
}

auto TypeChecker::checkUnannotatedCalls(const ast::Program& program) -> void {
    (void)program;
    std::set<std::string> checked;
    const auto said = [](const Diagnostic& diagnostic) {
        const auto& at = diagnostic.location;
        return std::string(at.file) + ":" + std::to_string(at.line) + ":" +
               std::to_string(at.column) + "\n" + diagnostic.message;
    };
    const auto place = [](const SourceLocation& at) {
        return std::string(at.file) + ":" + std::to_string(at.line) + ":" +
               std::to_string(at.column);
    };
    std::set<std::string> reported;
    // A call already rejected where it is written (an argument that does not
    // fit, a function its argument lacks) has its error; checking the body
    // with that argument would say the same thing again.
    std::vector<SourceLocation> rejectedAt;
    for (const auto& diagnostic : *m_diagnostics) {
        reported.insert(said(diagnostic));
        if (diagnostic.level == Diagnostic::Level::Error) {
            rejectedAt.push_back(diagnostic.location);
        }
    }
    // Calls a check finds in a body are checked in turn, up to a bound: a
    // recursive function called with ever larger types would not end.
    std::vector<DemandedCall> pending = m_demandedCalls;
    constexpr std::size_t kMaxChecks = 512;
    for (std::size_t next = 0; next < pending.size() && checked.size() < kMaxChecks; ++next) {
        const auto call = pending[next];
        const auto* def = unannotatedFunction(call.function);
        if (!def) {
            continue;
        }
        const auto within = [&](const SourceLocation& at) {
            if (at.file != call.location.file) {
                return false;
            }
            if (call.location.startOffset >= 0 && call.location.endOffset > 0 &&
                at.startOffset >= 0) {
                return at.startOffset >= call.location.startOffset &&
                       at.startOffset < call.location.endOffset;
            }
            return place(at) == place(call.location);
        };
        if (std::any_of(rejectedAt.begin(), rejectedAt.end(), within)) {
            continue;
        }
        const auto arguments = settledArguments(*def, call.argTypes);
        if (!arguments) {
            continue;
        }
        std::string key = def->name;
        for (const auto& argument : *arguments) {
            key += "\n" + typeToString(argument);
        }
        if (!checked.insert(key).second) {
            continue;
        }
        auto body = checkBodyAt(*def, *arguments);
        // What the copy's check found in its body that the first check did
        // not: those calls are checked next, and its errors are this call's.
        pending.insert(pending.end(), body.calls.begin(), body.calls.end());

        std::string passed;
        for (const auto& argument : *arguments) {
            passed += (passed.empty() ? "" : ", ") + typeToString(argument);
        }
        for (auto& diagnostic : body.diagnostics) {
            if (diagnostic.level != Diagnostic::Level::Error ||
                !reported.insert(said(diagnostic)).second) {
                continue;
            }
            diagnostic.notes.push_back(
                {call.location, "in this call of `" + def->name + "`, with " + passed});
            m_diagnostics->push_back(std::move(diagnostic));
        }
    }
}

auto TypeChecker::forgetAnswers(const ast::FunctionDef& copy) -> void {
    std::unordered_set<const ast::Expr*> nodes;
    std::unordered_set<const ast::DotCall*> calls;
    std::function<void(const ast::Expr&)> collect = [&](const ast::Expr& expr) {
        nodes.insert(&expr);
        if (const auto* call = std::get_if<ast::DotCall>(&expr.kind)) {
            calls.insert(call);
        }
        ast::forEachChild(expr, [&](const ast::ExprPtr& child) { collect(*child); });
    };
    for (const auto& clause : copy.clauses) {
        for (const auto& expr : clause.body) {
            if (expr) {
                collect(*expr);
            }
        }
    }
    const auto forget = [](auto& table, const auto& keys) {
        for (const auto* key : keys) {
            table.erase(key);
        }
    };
    forget(m_typeMap, nodes);
    forget(m_assignmentTargetTypes, nodes);
    forget(m_valueAssignments, nodes);
    forget(m_decidedCalls, nodes);
    forget(m_localDefinitions, nodes);
    forget(m_nameUses, nodes);
    forget(m_scopeNames, nodes);
    forget(m_namespaceRoots, nodes);
    forget(m_captureCalls, nodes);
    forget(m_ownerCaptureCalls, nodes);
    forget(m_liftedOperators, nodes);
    forget(m_calledModules, nodes);
    forget(m_optionalFields, nodes);
    forget(m_selectedCallSignatures, nodes);
    forget(m_captureSignatures, nodes);
    forget(m_capturesIntoFoul, nodes);
    forget(m_calledFunctions, nodes);
    forget(m_referencedConstants, nodes);
    forget(m_floatLiterals, nodes);
    forget(m_typeVariableReceivers, nodes);
    forget(m_letterReceiverCalls, nodes);
    forget(m_defaultedCalls, nodes);
    forget(m_typeArguments, nodes);
    forget(m_importedTypeBindings, nodes);
    forget(m_justArguments, nodes);
    forget(m_calledTypeValues, nodes);
    forget(m_resolvedCalls, calls);
    forget(m_staticTypeOfCalls, calls);
    forget(m_moduleInfoCalls, calls);
    forget(m_foreignModuleInfoCalls, calls);
    forget(m_supportsCalls, calls);
    forget(m_functionTypeArguments, calls);
}

} // namespace kex::semantic

namespace kex::semantic {

// `List.wrap(1)`, `Optional.wrap(1)`: a requirement with no receiver of its own
// (Monad's `wrap : A -> F<A>`) of a trait over constructors, called on a type
// named by its constructor. It is that type's own function, at the type
// applied to fresh letters (`[A]` for List), so the call is checked, and
// answered, as `[A].wrap(1)` would be.
auto TypeChecker::namedConstructorCall(
    const std::string& name, const ast::Expr& expr, const ast::DotCall& call) -> TypePtr {
    if (lookupVar(name) || m_bodyTypeVars.contains(name)) {
        return nullptr;
    }
    for (const auto& [_, trait] : m_traits.all()) {
        if (trait.paramKinds.empty() || trait.paramKinds[0] == 0) {
            continue;
        }
        const bool required = std::any_of(
            trait.requiredFunctions.begin(), trait.requiredFunctions.end(), [&](const auto& r) {
                return r.name == call.name && implicitReceivers(r) == 1 &&
                       requirementParams(r).size() == call.args.size();
            });
        if (!required) {
            continue;
        }
        const auto implementors = m_traits.implementorsOf(trait.name);
        if (std::find(implementors.begin(), implementors.end(), name) == implementors.end()) {
            continue;
        }
        std::size_t arity = trait.paramKinds[0];
        if (const auto local = m_declaredTypeArity.find(name); local != m_declaredTypeArity.end()) {
            arity = local->second;
        } else if (m_importedInterfaces) {
            if (const auto imported = m_importedInterfaces->typeArities.find(name);
                imported != m_importedInterfaces->typeArities.end()) {
                arity = imported->second;
            }
        }
        std::vector<TypePtr> letters;
        for (std::size_t i = 0; i < arity; ++i) {
            letters.push_back(freshTypeVar());
        }
        std::vector<TypePtr> argTypes{applyConstructor(Type::named(name), std::move(letters))};
        for (const auto& arg : call.args) {
            argTypes.push_back(arg ? inferExpr(*arg) : Type::unknown());
        }
        auto result = checkCall(call.name, argTypes, expr.location, true, &call, &expr);
        answerThroughTypeDispatcher(expr, call);
        return result;
    }
    return nullptr;
}

auto TypeChecker::answerThroughTypeDispatcher(const ast::Expr& expr, const ast::DotCall& call)
    -> void {
    m_decidedCalls[&expr] = {CallKind::Dispatch, call.name};
    // A program defining its own keeps its dispatcher, which falls back to it.
    if (m_receiverSignatures.contains(call.name) || !m_importedInterfaces) {
        return;
    }
    const auto providers = m_importedInterfaces->receiverFunctions.find(call.name);
    if (providers == m_importedInterfaces->receiverFunctions.end()) {
        return;
    }
    const int arity = static_cast<int>(call.args.size()) + 1;
    for (const auto& provider : providers->second) {
        if (provider.backendModule == names::kPreludeModule &&
            provider.backendFunction == call.name && provider.backendArity == arity) {
            m_resolvedCalls[&call] = dispatcherTarget(provider);
            return;
        }
    }
}

} // namespace kex::semantic

namespace kex::semantic {

// A nominal type declared with no constructors of its own: an opaque library
// handle (`type UnixConnection`), not an alias, a trait, a distinct type, a
// record or an ADT, so no constructor pattern can match its values.
auto TypeChecker::declaredWithoutConstructors(const std::string& name) const -> bool {
    if (m_traits.lookup(name) || m_typeAliases.count(name) || m_distinctTypes.count(name) ||
        m_adtVariants.count(name) || m_recordFields.count(name)) {
        return false;
    }
    return m_declaredTypeNames.count(name) ||
           (m_importedInterfaces && m_importedInterfaces->typeNames.count(name));
}

auto TypeChecker::checkPrivateSlot(
    const std::string& name, const TypePtr& state, const ast::DotCall* call) -> void {
    const auto* named = std::get_if<NamedType>(&resolve(state)->kind);
    if (!named) {
        return;
    }
    const auto hidden = m_privateMakeFunctions.find(named->name + "#" + name);
    if (hidden == m_privateMakeFunctions.end()) {
        // A private slot of another unit's serving: only its own module sends it.
        if (!m_importedInterfaces) {
            return;
        }
        const auto functions = m_importedInterfaces->receiverFunctions.find(name);
        if (functions == m_importedInterfaces->receiverFunctions.end()) {
            return;
        }
        for (const auto& function : functions->second) {
            if (!function.privateSlot || function.signature.params.empty()) {
                continue;
            }
            const auto* receiver =
                std::get_if<NamedType>(&resolve(function.signature.params.front())->kind);
            if (receiver && receiver->name == kex::names::kServerType &&
                receiver->typeArgs.size() == 1) {
                receiver = std::get_if<NamedType>(&resolve(receiver->typeArgs.front())->kind);
            }
            if (receiver && receiver->name == named->name && !withinModule(function.sourceModule)) {
                error(
                    diag::Code::PrivateSlot,
                    call && call->receiver ? call->receiver->location : SourceLocation{},
                    {{"name", name}, {"type", named->name}});
                return;
            }
        }
        return;
    }
    // Inside a module, the module is the boundary, as for a private `make`
    // function. At the top level, which every caller is "within", only the
    // state type's own blocks: its `serving` and `make` blocks, and
    // `make Server<X>`.
    const auto& modules = hidden->second;
    bool permitted = std::any_of(modules.begin(), modules.end(), [&](const std::string& module) {
        return !module.empty() && withinModule(module);
    });
    if (!permitted && modules.contains("") && m_inMakeBlock && m_currentMakeType) {
        auto current = resolve(m_currentMakeType);
        const auto* inMake = std::get_if<NamedType>(&current->kind);
        if (inMake && inMake->name == kex::names::kServerType && inMake->typeArgs.size() == 1) {
            inMake = std::get_if<NamedType>(&resolve(inMake->typeArgs.front())->kind);
        }
        permitted = inMake && inMake->name == named->name;
    }
    if (!permitted) {
        error(
            diag::Code::PrivateSlot,
            call && call->receiver ? call->receiver->location : SourceLocation{},
            {{"name", name}, {"type", named->name}});
    }
}

auto TypeChecker::servingSlotWaits(const TypePtr& receiver, const std::string& name) const
    -> std::optional<bool> {
    auto type = resolve(receiver);
    const auto* named = std::get_if<NamedType>(&type->kind);
    if (named && named->name == kex::names::kServerType && named->typeArgs.size() == 1) {
        named = std::get_if<NamedType>(&resolve(named->typeArgs.front())->kind);
    }
    if (!named) {
        return std::nullopt;
    }
    const auto slots = m_servingSlots.find(named->name);
    if (slots == m_servingSlots.end()) {
        return std::nullopt;
    }
    const auto slot = slots->second.find(name);
    if (slot == slots->second.end()) {
        return std::nullopt;
    }
    return slot->second;
}

auto TypeChecker::checkServingDeclarations(const ast::MakeDef& serving) -> void {
    std::vector<const ast::FunctionDef*> functions;
    std::vector<const ast::TypeAnnotation*> annotations;
    const auto collect = [&](const auto& items) {
        for (const auto& item : items) {
            if (const auto* fn = std::get_if<std::unique_ptr<ast::FunctionDef>>(&item); fn && *fn) {
                functions.push_back(fn->get());
            } else if (const auto* ann = std::get_if<std::unique_ptr<ast::TypeAnnotation>>(&item);
                       ann && *ann) {
                annotations.push_back(ann->get());
            }
        }
    };
    collect(serving.body);
    for (const auto& item : serving.body) {
        if (const auto* block = std::get_if<std::unique_ptr<ast::VisibilityBlock>>(&item);
            block && *block) {
            collect((*block)->items);
        }
    }
    std::map<std::string, std::vector<const ast::FunctionDef*>> slots;
    for (const auto* fn : functions) {
        if (fn->isSlot) {
            slots[fn->name].push_back(fn);
        }
    }
    for (const auto* ann : annotations) {
        if (ann->implicitFrom && !slots.contains(ann->name)) {
            error(diag::Code::SlotDeclarationWithoutSlot, ann->location, {{"name", ann->name}});
        }
        if (!ann->implicitFrom && slots.contains(ann->name)) {
            error(
                diag::Code::SlotDeclaredWithReceiverAnnotation, ann->location,
                {{"name", ann->name}, {"written", ann->implicitThis ? ":>" : ":"}});
        }
    }
    for (const auto& [name, defs] : slots) {
        const auto* declaration = ast::slotDeclaration(serving, name);
        for (const auto* fn : defs) {
            if (fn->isAsync != defs.front()->isAsync) {
                error(diag::Code::SlotClausesDisagree, fn->location, {{"name", name}});
            }
        }
        std::size_t clauses = 0;
        for (const auto* fn : defs) {
            clauses += fn->clauses.size();
        }
        if (clauses > 1 && !declaration) {
            error(diag::Code::SlotClausesNeedDeclaration, defs.back()->location, {{"name", name}});
        }
        for (const auto* fn : defs) {
            const ast::TypeExpr* written = nullptr;
            for (const auto& clause : fn->clauses) {
                if (clause.returnAnnotation && *clause.returnAnnotation) {
                    written = clause.returnAnnotation->get();
                    break;
                }
            }
            const auto result = ast::slotResultName(*fn, declaration);
            if (fn->isAsync) {
                if (written && result != kex::names::kAsyncType) {
                    const auto type = ast::typeText(*written);
                    error(
                        diag::Code::AsyncSlotResult, fn->location,
                        {{"name", name},
                         {"fix", type == kex::names::kVoidType
                                     ? "drop `-> Void`"
                                     : "for an answer collected later, make it `slot " + name +
                                           " -> " + type + "` and call it in a `Task`"}});
                }
            } else if (result.empty() && !written) {
                error(diag::Code::SlotWithoutResult, fn->location, {{"name", name}});
            } else if (result == kex::names::kAsyncType) {
                error(diag::Code::AsyncOnBlockingSlot, fn->location, {{"name", name}});
            }
        }
    }
}

} // namespace kex::semantic

namespace kex::semantic {

auto TypeChecker::refusableSlotResult(const TypePtr& result) const -> bool {
    const auto* named = std::get_if<NamedType>(&resolve(result)->kind);
    if (!named || named->name != kex::names::kResultType || named->typeArgs.size() != 2) {
        return false;
    }
    const auto* error = std::get_if<NamedType>(&resolve(named->typeArgs[1])->kind);
    if (!error) {
        return false;
    }
    const auto last = error->name.substr(error->name.rfind('.') + 1);
    return last == kex::names::kSlotErrorType;
}

} // namespace kex::semantic

namespace kex::semantic {

auto senderSignature(
    const Signature& handler,
    const TypePtr& receiver,
    bool waits,
    const std::function<TypePtr(const TypePtr&)>& resolve) -> Signature {
    Signature remote = handler;
    if (!remote.params.empty()) {
        remote.params.front() = Type::named(kex::names::kServerType, {receiver});
    }
    remote.isFoul = true;
    if (!waits) {
        remote.result = Type::voidType();
        return remote;
    }
    TypePtr answer = handler.result;
    if (const auto* named = std::get_if<NamedType>(&resolve(handler.result)->kind);
        named && named->name == kex::names::kReplyType && named->typeArgs.size() == 1) {
        answer = named->typeArgs.front();
    }
    // A slot that can refuse, `T or! E`: one level for its sender, the
    // refusal and a failed message both in SlotError<E>.
    if (const auto* result = std::get_if<NamedType>(&resolve(answer)->kind);
        result && result->name == kex::names::kResultType && result->typeArgs.size() == 2) {
        remote.result = Type::named(
            kex::names::kResultType,
            {result->typeArgs[0], Type::named(kex::names::kSlotErrorType, {result->typeArgs[1]})});
        return remote;
    }
    remote.result = Type::named(kex::names::kResultType, {answer, Type::named("MessageError")});
    return remote;
}

} // namespace kex::semantic

namespace kex::semantic {

// Each call's letter only its result mentions (applyGenerics, checkCall): how
// the result was used must have said what it is, and that must implement the
// letter's bound. Left unknown, the backends would have nothing to pass for it.
auto TypeChecker::reportUninferredLetters() -> void {
    for (const auto& pending : m_pendingLetters) {
        const auto type = resolve(pending.variable);
        if (std::holds_alternative<TypeVar>(type->kind)) {
            error(
                diag::Code::UninferredTypeLetter, pending.location,
                {{"letter", pending.letter}, {"name", pending.callee}});
            continue;
        }
        if (!satisfiesTrait(type, pending.trait)) {
            error(
                diag::Code::InferredLetterUnmet, pending.location,
                {{"letter", pending.letter},
                 {"name", pending.callee},
                 {"trait", pending.trait},
                 {"type", typeToString(type)}});
        }
    }
    m_pendingLetters.clear();
}

} // namespace kex::semantic

namespace kex::semantic {

auto TypeChecker::BareArity::add(std::size_t needed, std::size_t written) -> void {
    required = std::min(required, needed);
    declared = std::min(declared, written);
}

auto TypeChecker::BareArity::reached() const -> std::optional<BareArity> {
    if (declared == std::numeric_limits<std::size_t>::max()) {
        return std::nullopt;
    }
    return *this;
}

auto TypeChecker::importedRequired(const ImportedFunction& function) -> std::size_t {
    if (function.signature.requiredParams) {
        return *function.signature.requiredParams;
    }
    auto required = function.signature.params.size();
    for (auto source = function.defaultSources.rbegin();
         source != function.defaultSources.rend() && !source->empty() && required > 0; ++source) {
        --required;
    }
    return required;
}

auto TypeChecker::bareFunctionArguments(const std::string& name) const -> std::optional<BareArity> {
    std::vector<Signature> visible;
    std::set<std::string> hidden;
    const auto* reached = reachableFreeFunctions(name, false, visible, hidden);
    if (!reached) {
        return std::nullopt;
    }
    BareArity arity;
    for (const auto& signature : *reached) {
        arity.add(
            signature.requiredParams.value_or(signature.params.size()), signature.params.size());
    }
    return arity.reached();
}

auto TypeChecker::qualifiedFunctionArguments(
    const std::string& module, const std::string& name, bool local) const
    -> std::optional<BareArity> {
    BareArity arity;
    if (local) {
        if (const auto found = m_userSignatures.find(kex::mangle::qualify(module, name));
            found != m_userSignatures.end()) {
            for (const auto& signature : found->second) {
                arity.add(
                    signature.requiredParams.value_or(signature.params.size()),
                    signature.params.size());
            }
        }
        return arity.reached();
    }
    if (!m_importedInterfaces) {
        return arity.reached();
    }
    const auto imported = m_importedInterfaces->modules.find(module);
    if (imported == m_importedInterfaces->modules.end()) {
        return arity.reached();
    }
    if (const auto exported = imported->second.exports.find(name);
        exported != imported->second.exports.end()) {
        for (const auto& function : exported->second) {
            arity.add(importedRequired(function), function.signature.params.size());
        }
    }
    return arity.reached();
}

auto TypeChecker::apartFunctionArguments(const std::string& name) const
    -> std::optional<BareArity> {
    BareArity arity;
    if (!m_importedInterfaces) {
        return arity.reached();
    }
    for (const auto& [moduleName, module] : m_importedInterfaces->modules) {
        if (!module.compiledApart || !moduleMemberImported(moduleName, name, true)) {
            continue;
        }
        if (const auto exported = module.exports.find(name); exported != module.exports.end()) {
            for (const auto& function : exported->second) {
                arity.add(importedRequired(function), function.signature.params.size());
            }
        }
    }
    return arity.reached();
}

auto TypeChecker::defaultedBareCall(const ast::Expr& expr, const std::string& name) -> TypePtr {
    auto call = std::make_unique<ast::Expr>();
    call->location = expr.location;
    call->kind = ast::FunctionCall{name, {}, {}, std::nullopt};
    auto type = inferExpr(*call);
    m_defaultedCalls[&expr] = call.get();
    m_defaultedCallNodes.push_back(std::move(call));
    return type;
}

auto TypeChecker::reportBareFunctionValue(
    const ast::Expr& expr, const std::string& name, std::size_t count) -> void {
    error(
        diag::Code::BareFunctionValue, expr.location,
        {{"name", name},
         {"count", std::to_string(count) + (count == 1 ? " parameter" : " parameters")}});
}

auto TypeChecker::bareNameCall(
    const ast::Expr& expr, const std::string& name, const std::optional<BareArity>& arity)
    -> TypePtr {
    if (!arity) {
        return nullptr;
    }
    if (arity->required > 0) {
        reportBareFunctionValue(expr, name, arity->required);
        return Type::unknown();
    }
    if (arity->declared > 0) {
        return defaultedBareCall(expr, name);
    }
    return nullptr;
}

} // namespace kex::semantic
