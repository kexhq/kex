// Checking a call (TypeChecker::checkCallCore): the functions a call may mean.
#include "../common/runtime_dir.hxx"
#include "../common/name_case.hxx"
#include "../common/mangle.hxx"
#include "typechecker.hxx"
#include "typechecker_call.hxx"
#include "typechecker_internal.hxx"
#include "../common/named_arguments.hxx"
#include "../common/source_name.hxx"
#include "../common/well_known.hxx"
#include <algorithm>
#include <set>
#include <utility>

namespace kex::semantic {

using namespace kex::semantic::detail;

auto TypeChecker::findUserFunctions(CallSite& site) -> std::optional<TypePtr> {
    std::set<std::string> hiddenModules;
    site.userSignatures = reachableFreeFunctions(
        site.name, site.isDotCall, site.visibleUserSignatures, hiddenModules);
    // The function a bare call's name means here, whichever of its clauses or overloads runs: the
    // one module every reachable declaration is from.
    if (site.userSignatures && !site.isDotCall && site.callExpr &&
        !kex::mangle::hasScope(site.name) &&
        (std::holds_alternative<ast::FunctionCall>(site.callExpr->kind) ||
         std::holds_alternative<ast::TaggedLiteral>(site.callExpr->kind))) {
        std::set<std::string> modules;
        for (const auto& signature : *site.userSignatures) {
            modules.insert(signature.declaringModule);
        }
        // Several modules declare it: this one or the nearest around it, else the one a `using`
        // here imports.
        const Signature* own = nullptr;
        for (const auto& signature : *site.userSignatures) {
            if (ownFreeFunction(signature) &&
                (!own || signature.declaringModule.size() > own->declaringModule.size())) {
                own = &signature;
            }
        }
        if (own) {
            modules = {own->declaringModule};
        } else if (modules.size() > 1) {
            std::erase_if(modules, [&](const std::string& module) {
                return module.empty() || !moduleMemberImported(module, site.name, true);
            });
        }
        if (modules.size() == 1) {
            noteCalledFunction(site, *modules.begin());
        }
    }
    if (!hiddenModules.empty()) {
        // Nothing in scope takes these arguments, but a module's function that is not in scope
        // would: say that, rather than reporting a mismatch against some unrelated prelude function
        // of the same name.
        const auto accepts = [&](const Signature& signature) {
            if (!signature.takes(site.argTypes.size())) {
                return false;
            }
            for (size_t i = 0; i < site.argTypes.size(); ++i) {
                if (site.argTypes[i] && !argumentFits(site, i, signature.params[i])) {
                    return false;
                }
            }
            return true;
        };
        // Only where the resolver let the name through — because some other function of that name
        // exists (`put` on Process.Shared); a name nothing in scope declares it has reported
        // already.
        const auto hiddenAccepts = [&] {
            const auto declared = m_userSignatures.find(site.name);
            return declared != m_userSignatures.end() &&
                   std::ranges::any_of(declared->second, [&](const Signature& signature) {
                       return hiddenModules.contains(signature.declaringModule) &&
                              accepts(signature);
                   });
        };
        if (!site.userSignatures && !hiddenModules.empty() && hiddenAccepts()) {
            const auto others = importedCandidateSignatures(site.name);
            // On a receiver (`1.zed`) the resolver does not stand in: with nothing else of the
            // name, no function or field, it is the hidden function or none (kexhq/kex#1542).
            const bool onlyHidden = site.isDotCall && others.empty() &&
                                    !m_receiverSignatures.contains(site.name) &&
                                    std::ranges::none_of(m_recordFields, [&](const auto& record) {
                                        return record.second.contains(site.name);
                                    });
            if ((!others.empty() && std::none_of(others.begin(), others.end(), accepts)) ||
                onlyHidden) {
                // One owner says which way it is out of reach; several are listed by that.
                std::string hidden;
                std::string privateOnes;
                for (const auto& module : hiddenModules) {
                    const bool isPrivate =
                        m_privateFreeFunctions.contains(module + "\n" + site.name);
                    auto& list = isPrivate ? privateOnes : hidden;
                    list += (list.empty() ? "" : ", ") + std::string("`") + module + "." +
                            site.name + "`";
                }
                if (hiddenModules.size() == 1) {
                    const auto& module = *hiddenModules.begin();
                    error(
                        privateOnes.empty() ? diag::Code::UndefinedFunctionNotImported
                                            : diag::Code::UndefinedFunctionPrivate,
                        site.loc,
                        {{"name", site.name},
                         {"function", module + "." + site.name},
                         {"module", module}});
                } else if (privateOnes.empty()) {
                    error(
                        diag::Code::UndefinedFunctionNoneImported, site.loc,
                        {{"name", site.name}, {"functions", hidden}});
                } else if (hidden.empty()) {
                    error(
                        diag::Code::UndefinedFunctionAllPrivate, site.loc,
                        {{"name", site.name}, {"functions", privateOnes}});
                } else {
                    error(
                        diag::Code::UndefinedFunctionHiddenOrPrivate, site.loc,
                        {{"name", site.name}, {"hidden", hidden}, {"private", privateOnes}});
                }
                return Type::unknown();
            }
        }
    }
    site.hasUser = site.userSignatures != nullptr;
    // A plain function of the program hides the library's of its name from `f(x, a)` (#343).
    site.hidesLibrary = site.hasUser && site.dotCall && site.dotCall->firstArgumentForm &&
                        std::ranges::any_of(*site.userSignatures, [&](const Signature& signature) {
                            return signature.takes(site.argTypes.size()) &&
                                   freeFunctionVisible(signature.declaringModule, site.name);
                        });
    site.functionIt = m_receiverSignatures.find(site.name);
    site.hasLocalFunctions = site.isDotCall && site.functionIt != m_receiverSignatures.end();
    return std::nullopt;
}

auto TypeChecker::typeOfField(CallSite& site) -> std::optional<TypePtr> {
    // A known record field is not an unrelated imported zero-argument function with the same
    // spelling (`Version.patch` vs HTTP.patch).
    if (site.isDotCall && site.argTypes.size() == 1 &&
        !(site.dotCall && site.dotCall->firstArgumentForm)) {
        // A distinct type over a record reads that record's fields.
        auto receiver = recordBehindDistinct(resolve(site.argTypes.front()));
        const auto mayReadField = [&]() {
            if (!site.dotCall || site.dotCall->parenthesized || site.dotCall->mutating) {
                return false;
            }
            for (const auto& [record, fields] : m_recordFields) {
                if (fields.count(site.name)) {
                    return true;
                }
            }
            if (m_importedInterfaces) {
                for (const auto& [record, fields] : m_importedInterfaces->recordFieldNames) {
                    if (fields.count(site.name)) {
                        return true;
                    }
                }
            }
            return false;
        };
        if (auto* named = std::get_if<NamedType>(&receiver->kind)) {
            if (auto record = findRecordFields(*named); record != m_recordFields.end()) {
                if (auto field = record->second.find(site.name); field != record->second.end()) {
                    // Same substitution the main field-access path does: a `Box<Integer>` reads
                    // `.items` as `[Integer]`, not as the declaration's bare parameter slot.
                    if (site.callExpr) {
                        m_decidedCalls[site.callExpr] = {
                            CallKind::FieldRead, resolveRecordName(named->name)};
                    }
                    return substituteInterfaceGenerics(field->second, named->typeArgs);
                }
            }
        } else if (auto* var = std::get_if<TypeVar>(&receiver->kind);
                   var && isInferenceVariable(*var) && var->id >= m_clauseVarMark &&
                   m_unannotatedParamVars.count(var->id)) {
            // An unannotated receiver reading a name that exactly one record declares as a field is
            // that record — decided HERE, before any function is considered. Left to the function
            // lookup below, a prelude function of the same name (`Weekday.name`,
            // `OptionConfig.run`) won instead and typed the receiver as ITS owner, so `let
            // describe(c) = c.name` became `Weekday -> String` (kexhq/kex#242). Only records THIS
            // program declares count: the imported ones (the prelude's `Kex.AST.*` alone declare
            // `name` several times) would make every common field name ambiguous. The fallback
            // after the function lookup applies the same uniqueness rule, over every record, when
            // no function matched at all; with two candidates there is no single answer, and
            // resolution carries on as before. Gated like the unannotated-call case above: only a
            // variable this clause created is its to bind.
            std::string matchedRecord;
            TypePtr matchedFieldType;
            for (const auto& recName : m_programRecords) {
                if (auto record = m_recordFields.find(recName); record != m_recordFields.end()) {
                    if (auto field = record->second.find(site.name);
                        field != record->second.end()) {
                        if (!matchedRecord.empty()) {
                            matchedRecord.clear();
                            break;
                        }
                        matchedRecord = recName;
                        matchedFieldType = field->second;
                    }
                }
            }
            if (!matchedRecord.empty()) {
                unifyVar(var->id, Type::named(matchedRecord));
                if (site.callExpr) {
                    m_decidedCalls[site.callExpr] = {CallKind::FieldRead, matchedRecord};
                }
                return matchedFieldType;
            }
            // Several records may supply the field. That uncertainty does not make an unrelated
            // function its owner: keep the read gradual and let runtime record dispatch select the
            // slot.
            if (mayReadField()) {
                return Type::unknown();
            }
        } else if ((isUndetermined(receiver)) && mayReadField()) {
            return Type::unknown();
        } else if (auto* optional = std::get_if<OptionalType>(&receiver->kind)) {
            // `.field` on an optional used to pass here and then break three different ways at run
            // time — a crash on BEAM, "Undefined function" in the interpreter, or (worst) the whole
            // record silently interpolated where the field was asked for. Neither backend maps a
            // field over an optional, so the checker says it: unwrap first. Only when the inner
            // type really has the field — `.or`/`.map` are dot calls that must keep resolving
            // normally (kexhq/kex#294). Once said, the read is done: going on to the function
            // lookup only blamed an unrelated same-named function as well (`name : Weekday ->
            // String`, kexhq/kex#699).
            auto inner = resolve(optional->inner);
            std::optional<OptionalField> read;
            if (auto* innerNamed = std::get_if<NamedType>(&inner->kind)) {
                if (auto record = findRecordFields(*innerNamed); record != m_recordFields.end()) {
                    if (const auto field = record->second.find(site.name);
                        field != record->second.end()) {
                        read = OptionalField{record->first, field->second};
                    }
                }
                if (!read && m_importedInterfaces) {
                    auto record = m_importedInterfaces->recordFieldNames.find(innerNamed->name);
                    if (record != m_importedInterfaces->recordFieldNames.end() &&
                        record->second.count(site.name)) {
                        read = OptionalField{innerNamed->name, Type::unknown()};
                    }
                }
            } else if (auto* innerRecord = std::get_if<RecordType>(&inner->kind)) {
                for (const auto& [fieldName, type] : innerRecord->fields) {
                    if (fieldName == site.name) {
                        read = OptionalField{typeToString(inner), type};
                    }
                }
            }
            if (read) {
                // At the field's name: the call's own location is past its end.
                error(
                    diag::Code::FieldOfOptional,
                    site.dotCall && site.dotCall->nameLocation.line > 0 ? site.dotCall->nameLocation
                                                                        : site.loc,
                    {{"field", site.name},
                     {"inner", typeToString(inner)},
                     {"receiver", typeToString(receiver)},
                     {"example", ".map { |v| v." + site.name + " }"}});
                if (site.callExpr) {
                    m_optionalFields.insert_or_assign(site.callExpr, std::move(*read));
                }
                return Type::unknown();
            }
        }
    }
    return std::nullopt;
}

auto TypeChecker::noteCalledFunction(const CallSite& site, const std::string& module) -> void {
    m_calledFunctions[site.callExpr] = module.empty() ? site.name : module + "." + site.name;
}

auto TypeChecker::fromLibrary(const Signature& signature) const -> bool {
    return isStandardLibrarySource(signature.declaredAt.file);
}

auto TypeChecker::candidateOrigin(const CallSite& site, const Signature& signature) const
    -> CandidateOrigin {
    const auto place = &signature - site.merged.data() - std::ptrdiff_t(site.localSigCount);
    const bool isImported = place >= 0 && place < std::ssize(site.importedFunctions);
    const auto* imported = isImported ? site.importedFunctions[place] : nullptr;
    if (site.sigs != &site.merged || ((place < 0 || imported) && fromLibrary(signature))) {
        return CandidateOrigin::Other;
    }
    if (place < 0 || (imported && imported->isReceiverFunction)) {
        return CandidateOrigin::Make;
    }
    const bool inScope = imported ? moduleMemberImported(imported->sourceModule, site.name, true)
                                  : freeFunctionVisible(signature.declaringModule, site.name);
    return inScope ? CandidateOrigin::Plain : CandidateOrigin::Other;
}

auto TypeChecker::findImportedFunctions(CallSite& site) -> void {
    if (site.hasLocalFunctions && !site.argTypes.empty()) {
        auto actual = resolve(site.argTypes[0]);
        for (const auto& sig : site.functionIt->second) {
            if (sig.params.empty()) {
                continue;
            }
            auto expected = resolve(sig.params[0]);
            auto* actualNamed = std::get_if<NamedType>(&actual->kind);
            auto* expectedNamed = std::get_if<NamedType>(&expected->kind);
            if (actualNamed && expectedNamed && actualNamed->name == expectedNamed->name) {
                if (!argMatchesParam(actual, expected)) {
                    site.hasReceiverRefinementConflict = true;
                }
            }
        }
    }

    std::string qualifiedModule;
    if (m_importedInterfaces) {
        if (kex::mangle::hasScope(site.name)) {
            qualifiedModule = kex::mangle::scopeOf(site.name);
            auto functionName = kex::mangle::memberOf(site.name);
            if (auto module = m_importedInterfaces->modules.find(qualifiedModule);
                module != m_importedInterfaces->modules.end()) {
                if (auto functions = module->second.exports.find(functionName);
                    functions != module->second.exports.end()) {
                    for (const auto& function : functions->second) {
                        site.importedFunctions.push_back(&function);
                    }
                }
            }
        } else if (site.isDotCall) {
            if (auto functions = m_importedInterfaces->receiverFunctions.find(site.name);
                functions != m_importedInterfaces->receiverFunctions.end()) {
                for (const auto& function : functions->second) {
                    if (importedFunctionVisible(
                            function, /*throughReceiver=*/true,
                            site.argTypes.empty() ? nullptr : site.argTypes[0])) {
                        site.importedFunctions.push_back(&function);
                    }
                }
            }
            // A function of a module `using` brings in from a unit compiled apart is a function on
            // its first parameter, as one merged into the program is (`text.scan(re)` under `using
            // Regex`). Only for a receiver it takes: `field.parse(text)` is Type.Field's, and an
            // unrelated `parse : OptionConfig -> ...` is no candidate. Only the library's are listed twice.
            for (const auto* function : usingImportedFunctions(site.name)) {
                if ((site.argTypes.empty() ||
                     argMatchesParam(site.argTypes.front(), function->signature.params.front())) &&
                    (!fromLibrary(function->signature) ||
                     !offeredAlready(site.importedFunctions, *function))) {
                    site.importedFunctions.push_back(function);
                }
            }
        } else {
            // Automatically-imported module exports step aside for a same-arity function the
            // program declares itself, which is what a bare call then runs: `get("hi", 42)` under
            // `using MyMod` dispatches to `MyMod.get`, and `parse("x")` with its own `parse`
            // declared runs that, not whichever prelude module(s) export a same-arity `parse`.
            // Without this, an import pair sharing the name failed the ambiguity check below before
            // the program's own declaration ever got a look (#343); `String.get : String -> Integer
            // -> Char?` matched a call and hid its wrong argument until run time (#324). A value
            // binding the program declares (`let layout = { |b| … }`, a single 0-param signature)
            // called with arguments is a call through the value it holds — the idiom handled below.
            // It shadows imports too: `NumberFormat.layout` in the prelude took `layout(live)` over
            // the program's own `layout` (Slick). A top-level value is not a signature at all (see
            // m_topLevelValueNames).
            const bool declaredValueCalled =
                !site.argTypes.empty() &&
                ((site.hasUser && site.userSignatures->size() == 1 &&
                  site.userSignatures->front().params.empty()) ||
                 (!site.hasUser && m_topLevelValueNames.count(site.name)));
            const bool declaredShadowsImport =
                declaredValueCalled ||
                (site.hasUser && std::any_of(
                                     site.userSignatures->begin(), site.userSignatures->end(),
                                     [&](const Signature& signature) {
                                         return signature.params.size() == site.argTypes.size();
                                     }));
            if (!declaredShadowsImport) {
                for (const auto& [moduleName, module] : m_importedInterfaces->modules) {
                    // Only the file-level prelude's functions are called bare, and a module's where
                    // a `using` brings it in. The other automatic imports (IO, ...) are there by
                    // name: `printLine("a")` checked clean and was undefined on both backends,
                    // which reach it only as `IO.printLine`.
                    if (!module.automaticImport ||
                        (moduleName != kFileLevelPreludeModule && !makeModuleVisible(moduleName))) {
                        continue;
                    }
                    if (auto functions = module.exports.find(site.name);
                        functions != module.exports.end()) {
                        for (const auto& function : functions->second) {
                            site.importedFunctions.push_back(&function);
                        }
                    }
                }
                // And those of a module `using` brings in from a unit compiled apart (`regex("-")`
                // under `using Regex`).
                for (const auto* function : usingImportedFunctions(site.name, false)) {
                    if (!offeredAlready(site.importedFunctions, *function)) {
                        site.importedFunctions.push_back(function);
                    }
                }
                // And those of a type, for a capture or a call on a function (`~even?`).
                if (const auto functions = m_importedInterfaces->receiverFunctions.find(site.name);
                    functions != m_importedInterfaces->receiverFunctions.end()) {
                    for (const auto& function : functions->second) {
                        if (importedFunctionVisible(function, /*throughReceiver=*/false)) {
                            site.importedFunctions.push_back(&function);
                        }
                    }
                }
            }
        }
    }
    // A module declared in the current compilation unit shadows a package module with the same
    // source identity. This matches runtime code-path precedence and prevents imported ownership
    // from hijacking local calls. A receiver function too, on a type one of those modules declares:
    // a stdlib unit compiled with the prelude's interface saw its own `Mock.Files.cannedRead`
    // twice, the source's and the interface's, and left `this.cannedRead(path)` to the value.
    if (!qualifiedModule.empty() && m_localModules.contains(qualifiedModule)) {
        site.importedFunctions.clear();
    }
    std::erase_if(site.importedFunctions, [&](const ImportedFunction* function) {
        if (!function->isReceiverFunction || function->signature.params.empty()) {
            return false;
        }
        const auto* receiver = std::get_if<NamedType>(&function->signature.params.front()->kind);
        return receiver && m_localModules.contains(kex::mangle::scopeOf(receiver->name));
    });
    if (site.hidesLibrary) {
        std::erase_if(site.importedFunctions, [&](const ImportedFunction* function) {
            return fromLibrary(function->signature);
        });
    }
}

auto TypeChecker::narrowImportedFunctions(CallSite& site) -> std::optional<TypePtr> {
    // A bare call this program declares nothing for names a function a `using` brought in from a
    // unit compiled apart (`regex(...)` under `using Regex`): that module's, whichever overload
    // runs. Only a function that takes this many arguments claims the call: `scan(text, re)` under
    // `using Template` is String's `scan` from Regex, called bare, not `Template.scan`, which takes
    // one.
    if (!site.isDotCall && !site.userSignatures && site.callExpr &&
        !kex::mangle::hasScope(site.name) &&
        (std::holds_alternative<ast::FunctionCall>(site.callExpr->kind) ||
         std::holds_alternative<ast::TaggedLiteral>(site.callExpr->kind))) {
        std::set<std::string> modules;
        for (const auto* function : site.importedFunctions) {
            const auto module = m_importedInterfaces->modules.find(function->sourceModule);
            if (!function->isReceiverFunction && !function->sourceModule.empty() &&
                function->signature.takes(site.argTypes.size()) &&
                module != m_importedInterfaces->modules.end() &&
                moduleMemberImported(function->sourceModule, site.name, true)) {
                modules.insert(function->sourceModule);
            }
        }
        if (modules.size() == 1) {
            noteCalledFunction(site, *modules.begin());
        }
    }
    // A receiver function hidden behind `using` can be the only overload whose labelled arguments
    // and types fit. Decide that here, from local functions and imported interfaces, so the
    // backends do not infer ownership.
    if (site.isDotCall && site.dotCall && !site.dotCall->namedArgs.empty() &&
        !kex::mangle::hasScope(site.name) && !site.argTypes.empty() &&
        std::all_of(site.argTypes.begin(), site.argTypes.end(), [&](const TypePtr& type) {
            return !containsOpenType(resolve(type));
        })) {
        std::vector<std::string> labels;
        for (const auto& [label, _] : site.dotCall->namedArgs) {
            labels.push_back(label);
        }
        const auto writtenPositional = site.dotCall->args.size();
        const auto positional = writtenPositional + bool(site.dotCall->block);
        const auto accepts = [&](const Signature& sig, const std::vector<std::string>& paramNames) {
            auto names = paramNames;
            if (names.size() == sig.params.size() && !names.empty()) {
                names.erase(names.begin());
            }
            if (sig.params.empty() || names.size() + 1 != sig.params.size() ||
                site.argTypes.size() != 1 + positional + labels.size() ||
                !argumentFits(site, 0, sig.params.front())) {
                return false;
            }
            if (!namedArgumentsFit(names, sig.defaulted(1), labels, positional)) {
                return false;
            }
            const auto placed = placeArguments(names, labels, positional);
            for (size_t i = 0; i < positional; ++i) {
                if (!argumentFits(
                        site, i < writtenPositional ? i + 1 : site.argTypes.size() - 1,
                        sig.params[placed.positionalSlots[i] + 1])) {
                    return false;
                }
            }
            for (size_t i = 0; i < labels.size(); ++i) {
                if (!argumentFits(
                        site, 1 + writtenPositional + i, sig.params[placed.labelSlots[i] + 1])) {
                    return false;
                }
            }
            return true;
        };
        std::string hidden;
        if (m_importedInterfaces) {
            const auto imported = m_importedInterfaces->receiverFunctions.find(site.name);
            if (imported != m_importedInterfaces->receiverFunctions.end()) {
                for (const auto& candidate : imported->second) {
                    if (candidate.foreignTarget && !importedFunctionVisible(candidate) &&
                        accepts(candidate.signature, candidate.paramNames) &&
                        (hidden.empty() || candidate.sourceModule < hidden)) {
                        hidden = candidate.sourceModule;
                    }
                }
            }
        }
        if (site.hasLocalFunctions) {
            for (const auto& candidate : site.functionIt->second) {
                if (candidate.makeModule.empty() || makeModuleVisible(candidate.makeModule) ||
                    candidate.params.empty() || !accepts(candidate, candidate.paramNames)) {
                    continue;
                }
                const auto* receiver =
                    std::get_if<NamedType>(&resolve(candidate.params.front())->kind);
                if (receiver && receiver->name.starts_with(candidate.makeModule + ".")) {
                    continue;
                }
                if (hidden.empty() || candidate.makeModule < hidden) {
                    hidden = candidate.makeModule;
                }
            }
        }
        if (!hidden.empty()) {
            const bool importedMatches = std::any_of(
                site.importedFunctions.begin(), site.importedFunctions.end(),
                [&](const ImportedFunction* candidate) {
                    return accepts(candidate->signature, candidate->paramNames);
                });
            const bool localMatches =
                site.hasLocalFunctions &&
                std::any_of(
                    site.functionIt->second.begin(), site.functionIt->second.end(),
                    [&](const Signature& candidate) {
                        return makeModuleVisible(candidate.makeModule) &&
                               accepts(candidate, candidate.paramNames);
                    });
            const bool userMatches =
                site.hasUser && std::any_of(
                                    site.userSignatures->begin(), site.userSignatures->end(),
                                    [&](const Signature& candidate) {
                                        return accepts(candidate, candidate.paramNames);
                                    });
            if (!importedMatches && !localMatches && !userMatches) {
                if (site.callExpr) {
                    m_decidedCalls[site.callExpr] = {CallKind::Hidden, hidden};
                }
                return Type::unknown();
            }
        }
    }
    if (site.isDotCall && !site.argTypes.empty()) {
        auto actual = resolve(site.argTypes[0]);
        auto* actualNamed = std::get_if<NamedType>(&actual->kind);
        if (actualNamed) {
            for (const auto* function : site.importedFunctions) {
                if (function->signature.params.empty()) {
                    continue;
                }
                auto expected = resolve(function->signature.params[0]);
                auto* expectedNamed = std::get_if<NamedType>(&expected->kind);
                if (expectedNamed && expectedNamed->name == actualNamed->name &&
                    !argMatchesParam(actual, expected)) {
                    site.hasReceiverRefinementConflict = true;
                    break;
                }
            }
        }
    }

    auto matchesActual = [&](const Signature& signature) {
        if (signature.params.size() != site.argTypes.size()) {
            return false;
        }
        for (size_t i = 0; i < signature.params.size(); i++) {
            if (!argumentFits(site, i, signature.params[i])) {
                return false;
            }
        }
        return true;
    };
    // A type's own `make` function comes before a function with the same parameters of a module no
    // `using` names, as it does once both are of the program: `user.enroll(password)` is `User`'s,
    // beside `DB.Repositories.Users.enroll(user, hash)` (two units compiled apart).
    if (site.isDotCall) {
        const auto offered = site.importedFunctions;
        std::erase_if(site.importedFunctions, [&](const ImportedFunction* function) {
            return !function->isReceiverFunction && matchesActual(function->signature) &&
                   !moduleMemberImported(function->sourceModule, site.name, true) &&
                   std::any_of(offered.begin(), offered.end(), [&](const ImportedFunction* own) {
                       return own->isReceiverFunction &&
                              own->backendModule != function->backendModule &&
                              matchesActual(own->signature) &&
                              sameParameters(own->signature, function->signature);
                   });
        });
        // Root-level opt-in stdlib modules are also present in the prebuilt artifact. Once
        // explicitly imported, their owned receiver function supersedes the artifact's duplicate
        // Prelude provider.
        const auto owned = site.importedFunctions;
        const auto receiver =
            site.argTypes.empty() ? Type::unknown() : resolve(site.argTypes.front());
        const auto* namedReceiver = std::get_if<NamedType>(&receiver->kind);
        std::erase_if(site.importedFunctions, [&](const ImportedFunction* function) {
            if (!namedReceiver || function->sourceModule != kex::names::kPreludeModuleName ||
                !matchesActual(function->signature)) {
                return false;
            }
            return std::any_of(owned.begin(), owned.end(), [&](const ImportedFunction* own) {
                return own != function && own->isReceiverFunction &&
                       own->sourceModule == namedReceiver->name && matchesActual(own->signature) &&
                       sameParameters(own->signature, function->signature);
            });
        });
    }
    // `importedFunctions` is built from `m_importedInterfaces`'s hash maps, so both which pair a
    // nested loop meets FIRST and which name within a pair ends up `left` vs `right` depend on the
    // host's hash order, not source order — the exact trap kexhq/kex#143 already named, and with
    // three or more same-signature providers (native prelude vs the wasm build's source-derived one
    // can disagree on how many that is) a short-circuiting first-found report picks a different
    // pair per platform on top of that. Scanning every colliding pair and keeping the
    // lexicographically smallest (by its own two names, sorted) makes the report a pure function of
    // WHICH modules collide, never of the order anything happened to iterate them in.
    std::optional<std::pair<std::string, std::string>> ambiguous;
    for (size_t i = 0; i < site.importedFunctions.size(); i++) {
        for (size_t j = i + 1; j < site.importedFunctions.size(); j++) {
            const auto& left = *site.importedFunctions[i];
            const auto& right = *site.importedFunctions[j];
            if (left.backendModule != right.backendModule && matchesActual(left.signature) &&
                matchesActual(right.signature) && sameParameters(left.signature, right.signature)) {
                auto pair = left.backendModule < right.backendModule
                                ? std::make_pair(left.backendModule, right.backendModule)
                                : std::make_pair(right.backendModule, left.backendModule);
                if (!ambiguous || pair < *ambiguous) {
                    ambiguous = std::move(pair);
                }
            }
        }
    }
    if (ambiguous) {
        error(
            site.isDotCall && !kex::mangle::hasScope(site.name)
                ? diag::Code::AmbiguousImportedReceiverFunction
                : diag::Code::AmbiguousImportedName,
            site.loc,
            {{"name", sourceName(site.name)},
             {"first", ambiguous->first},
             {"second", ambiguous->second}});
        return Type::unknown();
    }
    return std::nullopt;
}

auto TypeChecker::mergeCandidates(CallSite& site) -> std::optional<TypePtr> {
    for (const auto* function : site.importedFunctions) {
        site.importedSigs.push_back(function->signature);
        // The labels live on the import, not its signature. Without them an overloaded import never
        // counts as a uniform layout below, so `Supervisor.start(restart: :all, [...])` put the
        // list in the `restart` slot instead of the one the named argument left free.
        auto& copied = site.importedSigs.back();
        if (copied.paramNames.empty() && function->paramNames.size() == copied.params.size()) {
            copied.paramNames = function->paramNames;
        }
    }

    // A module's free function answers a dot call (`10.double`) only where its module is in scope:
    // inside it, or under a `using` naming it. Otherwise `findIndex {..}.or(..)` in the prelude's
    // `make String` took `Bits.or`. A prefix or qualified call is scoped by the resolver already.
    const auto freeFunctionInScope = [&](const Signature& signature) {
        return !site.isDotCall || kex::mangle::hasScope(site.name) ||
               signature.declaringModule.empty() || makeModuleVisible(signature.declaringModule);
    };
    // Calls made by ordinary user code should see the full local receiver interface. While checking
    // a make block's own implementation bodies, retain the existing permissive behavior unless the
    // receiver refinement itself is wrong; generic helper calls in those bodies are not yet
    // sufficiently substituted to validate without false positives.
    const bool hasConcreteReceiver = !site.argTypes.empty() && [&] {
        auto receiver = resolve(site.argTypes.front());
        return !isUndetermined(receiver);
    }();
    bool useLocalFunctions =
        site.hasLocalFunctions &&
        (!m_inMakeBlock || site.hasReceiverRefinementConflict || hasConcreteReceiver);
    // Permissive means "not decided here", not "the import": with this unit's own functions held
    // back, a same-named import was the only candidate left, won, and bound the receiver to ITS
    // type — `c.advance` inside `make Cursor` became the prelude's `Parsing.Input.advance`, a false
    // "returns Parsing.Input" error, and a BEAM call that died on the Cursor the walker handled.
    // The value decides when the call runs.
    if (site.hasLocalFunctions && !useLocalFunctions && !site.importedSigs.empty()) {
        if (site.callExpr) {
            decideDispatch(site.callExpr, site.name);
        }
        return Type::unknown();
    }
    // Local functions come FIRST. When a user type defines a function the prelude also provides and
    // both signatures match, the user's is the more specific one. Ordering imported first let a
    // GENERIC prelude signature win on type variables alone: `Map.get :> K -> V?` matched
    // `someMatch.get(1)` and the call lowered to `kex_prelude:get`, while the 3-argument form
    // (whose prelude counterpart did not match) correctly reached the local function — the same
    // call site resolving two different ways by arity. A local function whose receiver does not
    // match still simply isn't a match.
    if (!site.importedSigs.empty() || useLocalFunctions) {
        if (useLocalFunctions) {
            // A module-scoped `make` is also reachable through a value whose TYPE names that
            // module: `CollisionWeb.Server` already carries the qualification a `using` would
            // supply, and requiring one there would make a function unreachable from anywhere the
            // type itself is nameable.
            const auto receiverModule = [&]() -> std::string {
                if (!site.isDotCall || site.argTypes.empty()) {
                    return {};
                }
                auto* named = std::get_if<NamedType>(&resolve(site.argTypes[0])->kind);
                if (!named) {
                    return {};
                }
                // `Process.spawn`'s result is `Server<T>`, not `T` itself, so a slot call's
                // receiver carries the WRAPPER's bare name ("Server") here, never a dot — the
                // exemption below always missed it and fell back to requiring `T`'s module be
                // `using`-imported just to call a slot on a value whose type already names it in
                // full (`Server<Catalog.ServingShelf. Catalogue>`), the one shape this whole check
                // exists to exempt. Unwrap to the carried type before reading its module prefix,
                // same as an ordinary (unwrapped) receiver.
                if (named->name == kex::names::kServerType && named->typeArgs.size() == 1) {
                    if (auto* inner =
                            std::get_if<NamedType>(&resolve(named->typeArgs.front())->kind)) {
                        named = inner;
                    }
                }
                const auto dot = named->name.rfind('.');
                return dot == std::string::npos ? std::string{} : named->name.substr(0, dot);
            }();
            for (const auto& function : site.functionIt->second) {
                // A trait default as the trait declares it (`This -> ...`) answers only in the
                // trait's own bodies: a type implementing the trait has its own copy
                // (registerMakeSignature).
                if (!function.params.empty() &&
                    isThisPlaceholder(resolve(function.params.front()))) {
                    if (!site.argTypes.empty() &&
                        isThisPlaceholder(resolve(site.argTypes.front()))) {
                        site.merged.push_back(function);
                    }
                    continue;
                }
                if (outrankedFunction(site.functionIt->second, function) ||
                    (site.hidesLibrary && fromLibrary(function))) {
                    continue;
                }
                // A make for a type declared in its module, or in one nested in it (`make
                // Outer.Tcp.Conn` inside `Outer`), travels with that type's values, as the
                // hidden-call check below agrees.
                if (makeModuleVisible(function.makeModule) ||
                    (!function.makeModule.empty() &&
                     (function.makeModule == receiverModule ||
                      receiverModule.starts_with(function.makeModule + ".")))) {
                    site.merged.push_back(function);
                }
            }
            site.localSigCount = site.merged.size();
        }
        site.merged.insert(site.merged.end(), site.importedSigs.begin(), site.importedSigs.end());
        if (site.hasUser) {
            for (const auto& signature : *site.userSignatures) {
                if (freeFunctionInScope(signature)) {
                    site.merged.push_back(signature);
                }
            }
        }
        // Every candidate may have been filtered out as out-of-scope (a module-scoped `make` with
        // no `using`). That is "no such function", not "a function with no signatures" — fall
        // through to the record-field lookup and the undefined-function report below.
        if (!site.merged.empty()) {
            site.sigs = &site.merged;
        }
    } else if (site.hasUser) {
        for (const auto& signature : *site.userSignatures) {
            if (freeFunctionInScope(signature)) {
                site.merged.push_back(signature);
            }
        }
        if (!site.merged.empty()) {
            site.sigs = &site.merged;
        }
    }
    // A receiver that is a type applied with its head still a variable (`xs: F<Integer>` under `F
    // is Functor`, §8.2): only a higher-kinded trait's requirements answer it, and they answer
    // nothing else.
    if (site.isDotCall && !site.argTypes.empty()) {
        const auto receiver = resolve(site.argTypes.front());
        if (const auto* applied = std::get_if<TypeApp>(&receiver->kind);
            applied && !std::holds_alternative<NamedType>(resolve(applied->head)->kind)) {
            if (const auto requirements = m_higherKindedRequirements.find(site.name);
                requirements != m_higherKindedRequirements.end()) {
                site.merged = requirements->second;
                site.sigs = &site.merged;
            }
        }
    }
    // A requirement called on `this` in its trait's default: the requirement
    // answers, in the default's own letters (`item` in `this.fold(None) do
    // |acc, item|` is the default's `T`, which `acc` cannot hold).
    if (site.isDotCall && m_currentTrait && !site.argTypes.empty() &&
        isThisPlaceholder(resolve(site.argTypes.front()))) {
        std::vector<Signature> own;
        for (const auto& required : m_currentTrait->requiredFunctions) {
            if (required.name == site.name) {
                own.push_back(requirementSignature(required, *m_currentTrait, m_currentMakeType));
            }
        }
        if (!own.empty()) {
            answerByRequirement(site, std::move(own));
        }
    }
    // A field holding a function, called (`route.handler(request)`): that function is the call's
    // one candidate, matched as any other is, its receiver the record. Lowered as the field read it
    // is. It answers before every function sharing its name, as a field read does: those reach the
    // record only through UFCS, which a field of the receiver's own type outranks
    // (`program.update(msg, model)` beside the prelude's `update`, kexhq/kex#1326). A function of
    // the record's own `make` block still owns its name.
    const auto ownMakeFunction = [&] {
        const auto* record = std::get_if<NamedType>(&resolve(site.argTypes.front())->kind);
        if (!site.sigs || !record) {
            return false;
        }
        // A receiver a `make` block prepended has no source name (Signature::paramNames).
        return std::any_of(site.sigs->begin(), site.sigs->end(), [&](const Signature& signature) {
            if (signature.params.empty() ||
                signature.paramNames.size() >= signature.params.size()) {
                return false;
            }
            const auto* owner = std::get_if<NamedType>(&resolve(signature.params.front())->kind);
            return owner && owner->name == record->name;
        });
    };
    if (!site.answeredByRequirement && site.isDotCall && site.argTypes.size() > 1 &&
        !ownMakeFunction()) {
        if (auto field = calledFieldSignature(site.name, site.argTypes)) {
            site.merged = {std::move(field->first)};
            site.sigs = &site.merged;
            site.undecided.call = site.callExpr;
            site.undecided.dotCall = site.dotCall;
            site.undecided.decision = DecidedCall{CallKind::FieldRead, field->second};
            site.authoritative = true;
        }
    }
    return std::nullopt;
}

auto TypeChecker::answerByRequirement(CallSite& site, std::vector<Signature> requirements) -> void {
    site.merged = std::move(requirements);
    site.sigs = &site.merged;
    site.answeredByRequirement = true;
    site.authoritative = true;
    site.undecided.call = site.callExpr;
    site.undecided.dotCall = site.dotCall;
}

auto TypeChecker::typeWithoutCandidates(CallSite& site) -> TypePtr {
    // Record field access: `user.name` desugars to checkCall("name", [User]). Look up the field
    // type in the record registry before giving up. Resolve TypeVars first — the receiver may have
    // been constrained by a previous inference step.
    if (!site.argTypes.empty()) {
        auto receiver = recordBehindDistinct(mergedApplications(site.argTypes[0]));
        if (auto* named = std::get_if<NamedType>(&receiver->kind)) {
            auto ri = findRecordFields(*named);
            if (ri != m_recordFields.end()) {
                auto fi = ri->second.find(site.name);
                if (fi != ri->second.end()) {
                    // A field holding a function, called, is the call's candidate above
                    // (calledFieldSignature). Here a field is read, or one holding no function is
                    // called: an error unless what it holds is not known yet.
                    auto fieldType = substituteInterfaceGenerics(fi->second, named->typeArgs);
                    if (site.argTypes.size() > 1 && !isUndetermined(resolve(fieldType))) {
                        error(
                            diag::Code::WrongArgumentCount, site.loc,
                            {{"name", sourceName(site.name)},
                             {"expected", "1"},
                             {"actual", std::to_string(site.argTypes.size())}});
                        return Type::unknown();
                    }
                    if (site.callExpr) {
                        m_decidedCalls[site.callExpr] = {
                            CallKind::FieldRead, resolveRecordName(named->name)};
                    }
                    return fieldType;
                }
            }
        }
        if (auto fieldType = structuralField(receiver, site.name)) {
            // A field of a structural record (`r: { name: String } & R`).
            if (site.callExpr) {
                m_decidedCalls[site.callExpr] = {CallKind::FieldRead, typeToString(receiver)};
            }
            return fieldType;
        }
        // Trait-bounded receiver: `item.function()` where `item: SomeTrait`. Look up the function
        // in the trait's required functions to get return type.
        if (auto* ct = std::get_if<ConstrainedType>(&receiver->kind)) {
            if (const TraitDef* trait = m_traits.get(ct->traitName)) {
                for (const auto& req : trait->requiredFunctions) {
                    if (req.name == site.name) {
                        // Its `This` is the receiver: `acc.combine(x)` on an `A` answers an A.
                        return substituteThis(req.result, receiver);
                    }
                }
            }
        }
        if (auto* intersection = std::get_if<IntersectionType>(&receiver->kind)) {
            for (const auto& member : intersection->members) {
                auto* namedTrait = std::get_if<NamedType>(&member->kind);
                if (!namedTrait) {
                    continue;
                }
                if (const TraitDef* trait = m_traits.get(namedTrait->name)) {
                    for (const auto& req : trait->requiredFunctions) {
                        if (req.name == site.name) {
                            return req.result;
                        }
                    }
                }
            }
        }
        if (auto answered = claimedTraitAnswers(site.argTypes, site.name, site.callExpr)) {
            return answered;
        }
        // If the field name is unambiguously defined on exactly one record type, constrain a
        // TypeVar receiver to that record type.
        if (std::holds_alternative<TypeVar>(receiver->kind)) {
            std::string matchedRecord;
            TypePtr matchedFieldType;
            for (const auto& [recName, fields] : m_recordFields) {
                auto fi = fields.find(site.name);
                if (fi != fields.end()) {
                    if (!matchedRecord.empty()) {
                        matchedRecord.clear();
                        break;
                    }
                    matchedRecord = recName;
                    matchedFieldType = fi->second;
                }
            }
            if (!matchedRecord.empty()) {
                if (auto* tv = std::get_if<TypeVar>(&receiver->kind)) {
                    unifyVar(tv->id, Type::named(matchedRecord));
                }
                // Applied for the same reason as the named-receiver path above: arguments after a
                // function-valued field make the expression a call.
                for (size_t applied = 1; applied < site.argTypes.size();) {
                    auto* fn = std::get_if<FuncType>(&matchedFieldType->kind);
                    if (!fn) {
                        break;
                    }
                    applied += std::max<size_t>(fn->params.size(), 1);
                    matchedFieldType = fn->result;
                }
                return matchedFieldType;
            }
        }
    }
    // A dot call that resolved to nothing at all. It may still be legitimate — a make block further
    // down the file registers its `let` functions as they are CHECKED, so a call above one is
    // simply early — so record it and decide at the end of the program, when everything is
    // registered (see reportUnknownFunctions). Reported only with a CONCRETE receiver type. Without
    // one there is nothing to be sure about: a module-qualified call carries no value receiver at
    // all (`Compiled.Late.answer()`), and an inferred TypeVar means the checker simply does not
    // know yet — a constructor-pattern binding carries no type, and cross-file source modules are
    // invisible here. Uppercase names are namespaced CONSTRUCTORS, not functions.
    const bool concreteReceiver = !site.argTypes.empty() && [&] {
        const auto receiver = resolve(site.argTypes[0]);
        return !isUndetermined(receiver);
    }();
    if (site.isDotCall && concreteReceiver && !site.name.empty() &&
        !kex::mangle::hasScope(site.name) && !kex::startsUppercase(site.name)) {
        // `Kex.BACKEND.major` checked clean because `major` is a field of Kex.Version, then died at
        // runtime with badarg. The field lookup above already searched a known record receiver, and
        // a primitive or ADT has no fields at all. Only a DECLARED receiver type counts. One
        // reached through a guess may be wrong: `dep.name` binds `dep` to Weekday, the one type
        // with a `name` function, and `dep.version` is then a record field after all — also once
        // the guess has flowed on through `find` and `.try` and no inference variable is left to
        // see.
        const auto receiver = resolve(site.argTypes[0]);
        // An optional's field is its value's: when the value has it, the field-on-optional check
        // above reports it with its own advice, and when it has not, the field is no more there
        // than on the value itself. Judged on the value, `.names` on a `Culture?` is undefined as
        // it is on a `Culture` (kexhq/kex#699), not let through because some other record has a
        // `names` field.
        const auto* optional = std::get_if<OptionalType>(&receiver->kind);
        const auto valueType = optional ? resolve(optional->inner) : receiver;
        const auto* named = std::get_if<NamedType>(&valueType->kind);
        // Nor does a list, map, tuple or function: some record in the prelude having a `size` field
        // let `xs.size` check clean on a list, and fail at run time.
        const bool structural = std::holds_alternative<RecordType>(valueType->kind) ||
                                std::holds_alternative<OptionalType>(valueType->kind) ||
                                std::holds_alternative<IntersectionType>(valueType->kind) ||
                                std::holds_alternative<UnionType>(valueType->kind) ||
                                std::holds_alternative<ConstrainedType>(valueType->kind);
        // Nor does a type an imported module declares without fields: an opaque `type Range<A>`,
        // `Stream<A>` or `Feed<A>` is not a record, so a field another record has (`FileInfo.size`)
        // let `(1..3).size` check clean and then fail on the walker.
        const auto fieldless = [&](const std::string& typeName) {
            if (!m_importedInterfaces) {
                return false;
            }
            const auto& imported = *m_importedInterfaces;
            if (!imported.typeNames.count(typeName) || imported.typeAliases.count(typeName)) {
                return false;
            }
            // A record is keyed by its qualified identity too (`Culture` is `Culture.Culture`): any
            // record answering to the name keeps its fields.
            const auto namesIt = [&](const std::string& key) {
                return key == typeName ||
                       (key.size() > typeName.size() &&
                        key.compare(key.size() - typeName.size(), typeName.size(), typeName) == 0 &&
                        key[key.size() - typeName.size() - 1] == '.');
            };
            for (const auto& [key, _] : imported.recordFieldNames) {
                if (namesIt(key)) {
                    return false;
                }
            }
            for (const auto& [key, _] : imported.recordFields) {
                if (namesIt(key)) {
                    return false;
                }
            }
            return true;
        };
        const bool fieldMayExist =
            std::holds_alternative<TypeVar>(optional ? valueType->kind : site.argTypes[0]->kind) ||
            (optional && isUnknown(valueType)) || structural ||
            (named &&
             !(isPrimitiveTypeName(named->name) || m_adtVariants.count(named->name) ||
               !named->variant.empty() || (findRecordFields(*named) != m_recordFields.end()) ||
               fieldless(named->name)));
        m_unresolvedFunctions.push_back(
            {site.name, site.loc, typeToString(receiver), fieldMayExist, receiver,
             site.dotCall && site.dotCall->receiver ? site.dotCall->receiver->location : site.loc,
             hiddenOptInModule(site.name, receiver)});
        auto& imports = m_unresolvedFunctionImports.emplace_back(m_declarationImports);
        for (const auto& scope : m_importScopeStack) {
            imports.insert(imports.end(), scope.begin(), scope.end());
        }
    }
    // A default the receiver's type inherits from a trait it implements has no signature of its
    // own: the type answers it (MakeFunction).
    if (site.callExpr && site.isDotCall && !site.argTypes.empty()) {
        if (const auto own = ownTypeAnswers(site.argTypes, site.name)) {
            if (missesTraitArity(site.argTypes, site.name, site.loc)) {
                return Type::unknown();
            }
            m_decidedCalls[site.callExpr] = own->decision();
            return Type::unknown();
        }
    }
    // A type with no home module to answer for it (`"-".repeat(3)`, Monoid's default on String):
    // the value picks the body at run time.
    if (site.callExpr && site.isDotCall && concreteReceiver &&
        traitFunctionInReach(site.argTypes[0], site.name)) {
        if (missesTraitArity(site.argTypes, site.name, site.loc)) {
            return Type::unknown();
        }
        decideDispatch(site.callExpr, site.name);
        return Type::unknown();
    }
    // Every function of this name is a `make` for a type declared outside its module, in a module
    // not in scope here: the call is undefined wherever it runs, and says which `using` it lacks. A
    // make for its module's own type travels with that type's values, so a call on a receiver the
    // checker could not type may still reach it.
    if (site.callExpr && site.hasLocalFunctions && site.importedSigs.empty() && !site.hasUser) {
        std::string hidden;
        const bool allHidden = std::all_of(
            site.functionIt->second.begin(), site.functionIt->second.end(),
            [&](const Signature& function) {
                if (function.makeModule.empty() || makeModuleVisible(function.makeModule) ||
                    function.params.empty()) {
                    return false;
                }
                const auto* receiver =
                    std::get_if<NamedType>(&resolve(function.params.front())->kind);
                if (receiver && receiver->name.starts_with(function.makeModule + ".")) {
                    return false;
                }
                if (hidden.empty() || function.makeModule < hidden) {
                    hidden = function.makeModule;
                }
                return true;
            });
        if (allHidden && !hidden.empty()) {
            m_decidedCalls[site.callExpr] = {CallKind::Hidden, hidden};
        }
    }
    // Nothing in reach is called that. Checked without the prelude's interfaces, a call may still
    // name one of its functions.
    if (!site.isDotCall && site.callExpr && m_importedInterfaces &&
        !kex::mangle::hasScope(site.name) && !lookupVar(site.name) &&
        !bareNameDeclared(site.name)) {
        reportUndefined(
            std::holds_alternative<ast::TaggedLiteral>(site.callExpr->kind)
                ? UndefinedKind::Tag
                : UndefinedKind::Function,
            site.name, site.loc);
    }
    // A function called through a type's name (`Match.name`), the type no module, that neither the
    // type nor anything else answers: the backends have no `Match` to call it on, and failed it at
    // run time.
    if (site.isDotCall && site.callExpr && m_importedInterfaces &&
        kex::mangle::hasScope(site.name) &&
        !kex::startsUppercase(kex::mangle::memberOf(site.name))) {
        const auto scope = kex::mangle::scopeOf(site.name);
        const auto canonical = resolveRecordName(scope);
        const bool namesType = m_recordFields.contains(canonical) ||
                               m_adtVariants.contains(scope) ||
                               m_importedInterfaces->recordFieldNames.contains(scope) ||
                               m_importedInterfaces->recordFieldNames.contains(canonical);
        const bool namesModule = m_localModules.contains(scope) ||
                                 m_moduleReexports.contains(scope) ||
                                 m_importedModulePaths.contains(scope) ||
                                 m_importedInterfaces->modules.contains(scope) ||
                                 m_importedInterfaces->modules.contains(names::moduleAtom(scope));
        if (namesType && !namesModule) {
            error(
                diag::Code::UndefinedFunctionFor, site.loc,
                {{"name", kex::mangle::memberOf(site.name)}, {"receiver", scope}});
        }
    }
    return Type::unknown();
}

} // namespace kex::semantic
