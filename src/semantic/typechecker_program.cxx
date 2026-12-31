// Checking a whole program (TypeChecker::check): its declarations, then its bodies.
#include "ast/pattern_names.hxx"
#include "../common/signature_params.hxx"
#include "../ast/type_text.hxx"
#include "../ast/clone.hxx"
#include "../ast/walk.hxx"
#include "../common/mangle.hxx"
#include "typechecker.hxx"
#include "alias_cycles.hxx"
#include "make_owners.hxx"
#include "make_value_test.hxx"
#include "../common/stack_guard.hxx"
#include "analyzer.hxx"
#include "collect_pass.hxx"
#include "declaration_validator.hxx"
#include "module_rules.hxx"
#include "../common/runtime_dir.hxx"
#include "../common/well_known.hxx"
#include "typechecker_internal.hxx"
#include "../common/type_def_utils.hxx"
#include "exhaustiveness.hxx"
#include <algorithm>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <set>
#include <unordered_set>
#include <utility>

namespace kex::semantic {

using namespace kex::semantic::detail;

auto TypeChecker::check(
    const ast::Program& program,
    std::vector<Diagnostic>& diagnostics,
    const std::vector<std::string>& entryFiles) -> void {
    m_diagnostics = &diagnostics;
    m_reportedOutOfStack = false;
    m_entryFiles = entryFiles;
    m_checkedProgram = &program;
    resetForCheck();
    noteFileLocalNames(program);
    collectImports(program);
    collectModulesAndConstructors(program);
    notePreludeShadows(program);
    declareTypesAndFunctions(program);
    importAliases();

    // Alias bodies must see the canonical built-in types. Resolving an open row alias before this
    // point made its `String` field a nominal name while record declarations later used the real
    // String type; both printed the same but failed invariant row-field comparison.
    registerTypeAliases(program);
    reportAliasCycles(program);

    // The imported field types seeded above were spelled against the defining module's aliases and
    // never went through resolveTypeExpr; expand them now that the alias table is complete, so an
    // imported record compares the same way a locally declared one does.
    for (auto& [_, fields] : m_recordFields) {
        for (auto& [__, fieldType] : fields) {
            fieldType = expandTypeAliases(fieldType);
        }
    }
    settleConstructorPayloads();

    if (m_importedInterfaces) {
        for (const auto& trait : m_importedInterfaces->traits) {
            m_traits.define(trait);
            // A trait over a constructor (`Functor<F<_>>`) another unit declared: its requirements
            // are functions on any `F<…>`, as a local one's are (registerTraits).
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
    // Each in its own module: resolved at the top level, `Type.of(handlerType)` named no function,
    // and Net.HTTP's `Handler` was Unknown to every program that imported it.
    for (const auto& alias : m_computedAliases) {
        const auto outer = std::exchange(m_currentModulePath, alias.module);
        m_typeAliases[alias.identity] = resolveTypeQuery(*alias.query);
        m_currentModulePath = outer;
    }
    m_computedAliases.clear();
    validateDeclarations(program, m_traits, diagnostics);
    reportPendingUnknownTypes();
    noteTopLevelValueNames(program);
    registerDeclaredSignatures(program);
    registerMakeSignatures(program);
    m_moduleReexports.clear();
    registerExports(program);
    preRegisterFunctionSigs(program);

    // Topological ordering: check functions whose callees are all known before checking their
    // callers, so forward-reference calls use real (post-body-check) result types rather than
    // provisional TypeVars. SCCs (mutual recursion) are detected via back-edges in the DFS and kept
    // in their original relative order — pre-registration handles them.
    checkInOrder(program);
    popScope();
    decideCaptures();
    settleTypes();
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

auto TypeChecker::resetForCheck() -> void {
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
    m_declaredTypeArity.clear();
    m_adtVariants.clear();
    m_constructors.clear();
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
}

auto TypeChecker::noteFileLocalNames(const ast::Program& program) -> void {
    m_importedModulePaths.clear();
    m_programModules = std::make_shared<ProgramModules>(collectSymbols(program));
    // What a merged dependency's file declares outside its module is that file's own, as it is
    // where the file is compiled apart.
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
        // Not what the standard library declares at its top level: its interfaces hand those names
        // to every program, bare.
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
}

auto TypeChecker::collectImports(const ast::Program& program) -> void {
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
    // A `private do ... end` / `visible do ... end` block is a plain container: the declarations
    // inside it see exactly the imports that are active around it. Without this, annotations on
    // those functions resolved record names without the enclosing `using`, so the same record came
    // out qualified in one signature and bare in another.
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
    // The file each top-level `using` was written in. A module merged in from another file is not
    // in that `using`'s scope: the entry file's imports reached every dependency's declarations and
    // resolved THEIR bare names against what the application happened to import (kexhq/kex#476).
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
}

auto TypeChecker::collectModulesAndConstructors(const ast::Program& program) -> void {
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
        // What each constructor holds, as declared: `info` in `FunctionDef(info)` is a
        // `Kex.AST.FunctionInfo`.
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
                Constructor entry;
                entry.name = ctor;
                entry.adt = adt.name;
                entry.module = adt.module;
                entry.arity = declaredArity;
                const auto unit = m_importedInterfaces->modules.find(adt.module);
                entry.automatic = unit != m_importedInterfaces->modules.end() &&
                                  unit->second.automaticImport &&
                                  !topLevelTypeScoped(adt.module, adt.name);
                entry.typeParamCount = adt.typeParamCount;
                if (auto slots = adt.constructorTypeParamSlots.find(ctor);
                    slots != adt.constructorTypeParamSlots.end()) {
                    entry.slots = slots->second;
                }
                entry.payloadTypes = importedPayloads(adt, ctor);
                m_constructors.add(std::move(entry));
            }
        }
    }
}

auto TypeChecker::notePreludeShadows(const ast::Program& program) -> void {
    // The program's own top-level types that reuse a prelude type's name (`record ParseError`): its
    // values carry NamedType::shadowsPrelude, so the two stay different types under one spelling.
    m_preludeShadows.clear();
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
                        // Not the standard library's own: checked as a unit of a program (`using
                        // Date` on BEAM), its `record Date` is the prelude's, and as a shadow every
                        // `Date` in date.kex meant two types ("declared to return Date but body
                        // returns Date").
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
}

auto TypeChecker::declareTypesAndFunctions(const ast::Program& program) -> void {
    // The type names the program declares, before anything resolves an annotation (ADT payloads
    // below already do).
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
    // A module's functions too, private ones included, by their qualified names: `type Handler =
    // Type.of(handlerType)` inside `module Net.HTTP` names `Net.HTTP.handlerType`.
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
}

auto TypeChecker::importAliases() -> void {
    // Register built-in types (done before registerDeclaredSignatures so annotation TypeExprs can
    // resolve these names) Int is a user-facing alias for Integer (arbitrary precision).
    // Fixed-width integers are available as Int32, Int64, etc. `Atom` among them: without it the
    // annotation resolved to an unregistered NamedType("Atom") while an atom literal infers
    // PrimitiveType{Atom} — same printed name, different kind, so they never matched ("expects Atom
    // | Integer, but got Atom"). No "Float" entry — it's not a concrete Type, only a trait name
    // (TraitRegistry, phase 3), satisfied by Float32 and Float64.
    for (const auto name : builtinTypeNames()) {
        m_globals.set(std::string(name), builtinType(name));
    }

    m_globals.set("ENV", Type::map(Type::string(), Type::string()));

    // Imported aliases first; a locally declared name of the same spelling then overwrites it,
    // which is the precedence the rest of the checker uses. Each is held by its identity, and a
    // module's is listed under the module that declares it: a name written bare or qualified
    // reaches it through that module (reachImportedAlias), never by its spelling alone.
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
        // A module every program has (the prelude's) is reached bare, as its types are
        // (shortNameReaches); so is one no interface describes.
        for (const auto& [module, _] : m_moduleAliasMembers) {
            const auto owner = m_importedInterfaces->modules.find(module);
            if (owner == m_importedInterfaces->modules.end() || owner->second.automaticImport) {
                m_automaticAliasModules.push_back(module);
            }
        }
        std::sort(m_automaticAliasModules.begin(), m_automaticAliasModules.end());
    }

    // A slot of a `serving` block compiled on its own is called on its server as one declared here
    // is: `within:` is the call's, not an argument. Only a slot (`remoteSlot`): a module's own
    // `make Server<X>` functions (`client.get` of Net.HTTP, the prelude's `link`) are no slots.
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
}

auto TypeChecker::noteTopLevelValueNames(const ast::Program& program) -> void {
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
}

auto TypeChecker::checkInOrder(const ast::Program& program) -> void {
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

    // A top-level value binding (`let frame = Template.html(...)`, a synthetic main holding just
    // that `let`) is a declaration too: a function reading it needs its type, so it takes part in
    // this order under a key no function name can have.
    const auto valueKey = [](const std::string& name) { return "=" + name; };
    std::unordered_map<std::string, size_t> topLevelValues;
    for (size_t i = 0; i < program.items.size(); i++) {
        if (const auto* main = std::get_if<std::unique_ptr<ast::MainBlock>>(&program.items[i]);
            main && *main && (*main)->synthetic && (*main)->body.size() == 1 &&
            (*main)->body.front()) {
            // Every name the pattern binds, not just a lone `let name`: a function reading `scale`
            // from `let (scale, _) = ...` needs its type as much (kexhq/kex#692's fuzz).
            if (const auto* let = std::get_if<ast::LetExpr>(&(*main)->body.front()->kind);
                let && let->pattern) {
                ast::forEachSubPattern(*let->pattern, [&](const ast::Pattern& bound) {
                    if (const auto* var = std::get_if<ast::VarPattern>(&bound.kind)) {
                        topLevelValues.try_emplace(var->name, i);
                    } else if (const auto* typed = std::get_if<ast::TypePattern>(&bound.kind)) {
                        topLevelValues.try_emplace(typed->name, i);
                    } else if (const auto* record = std::get_if<ast::RecordPattern>(&bound.kind)) {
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

    // A top-level `make` or trait providing a function, under a key no function name can have. A
    // function calling one is checked after the block that defines it, so the call meets the
    // parameter types its body inferred: checked first, `w.pick { |c| c }` met `pick(pred) =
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

    // Collect direct call-dependencies for each FunctionDef. Only user-defined function names are
    // tracked; imported package functions are outside this compilation unit and need no ordering.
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
                // A constant (`let STEP = 5`) is a function without parameters, read by its bare
                // name. Checked after a function above it that read it, it had no type yet there
                // (kexhq/kex#1448).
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
    // A providing block is ordered only when a function reaches it, so the rest keep their place
    // after the functions.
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

    // DFS post-order toposort (handles cycles via visited/onStack sets; back-edge functions are
    // left in original order — pre-registration ensures they still type-check via shared TypeVar
    // unification).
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

    // Build check order: sorted fn names first (deps before callers), then any non-fn top-level
    // items in their original positions. We do two passes: first check all FunctionDefs in sorted
    // order, then check everything else (types, records, make blocks, main).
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
        // Check ALL FunctionDefs with this name (handles overloaded functions sharing a name — both
        // overloads must be checked and appended to the same overload set). Mark the name done only
        // after the full sweep.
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

auto TypeChecker::decideCaptures() -> void {
    // The function captures, now that what they flowed into is resolved. The capture's own type
    // says it best: a generic parameter's (`A -> Bool`) is the signature's variable, the capture's
    // is what it was used as.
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

    // The operator captures, now that their operands are decided. One still open went where any
    // type does, and is left to what it meets.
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
}

auto TypeChecker::settleTypes() -> void {
    // `m_typeMap` records each expression's type as it was INFERRED, which for anything inferred
    // before its unification is a bare TypeVar; the concrete type only lives in `m_subst`.
    // Consumers outside this class (IR lowering, via Analyzer::typeMap) have no access to the
    // substitution, so they saw `T1` where the checker itself would say `P` — and BEAM lowering
    // silently sent `let p = this; p.advance` to the prelude instead of the receiver's own `make`
    // block. Resolve once, here, so every consumer reads the answer the checker actually reached.
    // Unbound vars resolve to themselves, so a genuinely un-inferred expression is unchanged.
    // Resolved all the way through: a variable bound inside a type (`T7` of `Result<Integer, T7>`)
    // is resolved too, not only one the whole type is.
    for (auto& [expr, type] : m_typeMap) {
        type = resolvedThroughout(type);
    }
    // A type too large to write out (kexhq/kex#1243) is one no consumer can walk: a value doubled
    // forty times over (`let a1 = (a0, a0)`, ...) has 2^40 parts, and hover, lowering and every
    // message read types as trees. Each such expression is left unknown, and the first in the
    // source says why. Measured after every type is resolved, so no node the sizes remember is
    // freed while they are counted.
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
    // Same reasoning for pattern bindings: a binding's type is often a fresh variable at the point
    // the pattern is walked, and only a later use says what it is.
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
}

} // namespace kex::semantic
