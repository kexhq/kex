// IR construction helpers functions of Lowering, out of line (see lowering.hxx).
#include "lowering.hxx"
#include "runtime_modules.hxx"
#include "primitives.hxx"
#include "passes/bool_conditions.hxx"

namespace kex::ir {

auto Lowering::litInt(std::int64_t v) -> ExprPtr {
    return lit(LitKind::Int, std::to_string(v));
}

// `{<<"file.kex">>, Line, Column}` for the expression being lowered, or the
// atom `none` where the AST carries no location (generated code). Used by
// the testing DSL — see the describe/it case in lowerFunctionCall.
auto Lowering::sourceLocationTuple() -> ExprPtr {
    if (!currentLoc || currentLoc->line <= 0) {
        return lit(LitKind::Atom, "none");
    }
    std::vector<ExprPtr> parts;
    parts.push_back(lit(LitKind::String, std::string(currentLoc->file)));
    parts.push_back(litInt(currentLoc->line));
    parts.push_back(litInt(currentLoc->column));
    auto tuple = std::make_unique<Expr>();
    tuple->node = MakeTuple{std::move(parts)};
    return tuple;
}

auto Lowering::one(ExprPtr a) -> std::vector<ExprPtr> {
    std::vector<ExprPtr> v;
    v.push_back(std::move(a));
    return v;
}

auto Lowering::two(ExprPtr a, ExprPtr b) -> std::vector<ExprPtr> {
    std::vector<ExprPtr> v;
    v.push_back(std::move(a));
    v.push_back(std::move(b));
    return v;
}

auto Lowering::three(ExprPtr a, ExprPtr b, ExprPtr c) -> std::vector<ExprPtr> {
    std::vector<ExprPtr> v;
    v.push_back(std::move(a));
    v.push_back(std::move(b));
    v.push_back(std::move(c));
    return v;
}

// Atomize an already-lowered IR expr: bind to a fresh Let if it isn't a
// Var/Lit, recording the binding.
auto Lowering::atomize_ir(ExprPtr e, std::vector<Binding>& binds) -> ExprPtr {
    if (std::holds_alternative<Var>(e->node) || std::holds_alternative<Lit>(e->node)) {
        return e;
    }
    auto name = fresh();
    binds.push_back({name, std::move(e)});
    return var(name);
}

// Foul by NAME, minus any arity known to be pure. One BEAM module holds
// both: a capability stand-in's `foul put(url, body)` and `Map`'s pure
// `put` are both `kex_prelude:put`, and marking the name alone appended a
// capability context to every `map.put(k, v)` — `kex_prelude:put/4`, which
// does not exist.
//
// Arity ALONE cannot decide it either: a capture (`~IO.printLine`) reaches
// here with the arity of the closure rather than of the call, and an
// overload set records only one arity per name, so keying on arity dropped
// the context from `ENV.get(key)` while keeping it for `get(key, default)`.
// Subtracting the arities that are positively known to be pure keeps every
// call that was right before and fixes the collisions (kexhq/kex#143).
auto Lowering::isFoulBackendTarget(const std::string& mod, const std::string& fn, int arity)
    -> bool {
    if (!externalModules) {
        return false;
    }

    if (!foulBackendTargetsBuilt) {
        foulBackendTargetsBuilt = true;
        // Each entry is `Module.member/arity` — one per overload, since one
        // name can be foul at some arities and pure at others.
        for (const auto& entry : externalModules->foulExports) {
            auto slash = entry.rfind('/');
            if (slash == std::string::npos) {
                continue;
            }
            const auto qualKey = entry.substr(0, slash);
            // The member is after the LAST dot. Split at the first one, a
            // nested module's `Time.Clock.now` was filed as `Time`'s `now`,
            // and `Time.Clock.now()` went out without its context
            // (`undef` for 'Kex.Time.Clock':now/0).
            auto dot = qualKey.rfind('.');
            if (dot == std::string::npos) {
                continue;
            }
            auto atom = externalModules->nameToAtom.find(qualKey.substr(0, dot));
            auto beamFn = externalModules->exportToBeamFn.find(qualKey);
            if (atom == externalModules->nameToAtom.end() ||
                beamFn == externalModules->exportToBeamFn.end()) {
                continue;
            }
            foulBackendTargets.insert(foulKey(atom->second, beamFn->second));
        }
        // Receiver functions resolve through their own table, so their
        // foulness has to be folded in as well — `cli.run(...)` reaches
        // the prelude this way, not through exportToBeamFn.
        for (const auto& [_, providers] : externalModules->receiverFunctions) {
            for (const auto& provider : providers) {
                if (provider.isFoul) {
                    foulBackendTargets.insert(foulKey(provider.moduleAtom, provider.beamFunction));
                } else {
                    pureBackendTargets.insert(
                        foulKey(provider.moduleAtom, provider.beamFunction, provider.beamArity));
                }
            }
        }
    }
    return foulBackendTargets.count(foulKey(mod, fn)) > 0 &&
           pureBackendTargets.count(foulKey(mod, fn, arity)) == 0;
}

auto Lowering::foulKey(const std::string& mod, const std::string& fn) -> std::string {
    return mod + ":" + fn;
}

auto Lowering::foulKey(const std::string& mod, const std::string& fn, int arity) -> std::string {
    return mod + ":" + fn + "/" + std::to_string(arity);
}

auto Lowering::lowerReceiveTimeout(const ast::ExprPtr& timeout) -> ExprPtr {
    if (std::holds_alternative<ast::IntLiteral>(timeout->kind)) {
        return lower(timeout);
    }
    return callE(runtime::kTime, "timeout_ms", 1, one(lower(timeout)));
}

auto Lowering::callE(std::string mod, std::string fn, int arity, std::vector<ExprPtr> args)
    -> ExprPtr {
    if (threadsCapabilities() && !mod.empty() && isFoulBackendTarget(mod, fn, arity)) {
        args.push_back(currentContext());
        ++arity;
    }
    auto e = std::make_unique<Expr>();
    e->node = Call{std::move(mod), std::move(fn), arity, std::move(args), false};
    return e;
}

auto Lowering::intrin(Op op, std::vector<ExprPtr> args, Operands operands) -> ExprPtr {
    auto e = std::make_unique<Expr>();
    e->node = Intrinsic{op, std::move(args), {}, operands};
    return e;
}

// Run `body`, then kex_test:maybe_print_summary() (which prints the
// describe/it pass/fail tally, or nothing if no tests ran), returning
// body's value. Wraps every main.
auto Lowering::withTestSummary(ExprPtr body) -> ExprPtr {
    std::string r = fresh("R");
    return makeLet(
        r, std::move(body),
        makeLet(fresh("Sum"), callE(runtime::kTests, "maybe_print_summary", 0, {}), var(r)));
}

// What this module tells the runtime about its types, as the body of its
// `__kex_registry/0`: a map from each registry table (kex_io's
// register_entries/2) to this module's entries in it, or nullptr when it has
// none. Only the compiler knows which tuples are records and variants, and the
// runtime needs that to render `Name { field: value }` / `Tag(args)` instead of
// plain tuples, to dispatch on a value's type and to answer `Type.fields`.
//
// The runtime asks for it the first time a lookup misses; a program that never
// displays a record or asks a type about itself never does. Registering as
// each module loaded (`on_load`) made the VM load those modules one by one,
// and cost a large program most of its start.
//
// Only for the types this module declares or extends, and those of another
// module it constructs values of (`built`): every other module answers for
// its own. Registering everything it could see put every stdlib record into
// every module.
auto Lowering::traitFunctionEntries(
    const std::string& moduleName, const std::vector<FunDef>& functions) -> std::vector<ExprPtr> {
    std::vector<ExprPtr> entries;
    // The prelude's own implementations are reached through its dispatchers.
    if (lowersPrelude) {
        return entries;
    }
    const auto tupleOf = [](std::vector<ExprPtr> items) {
        auto tuple = std::make_unique<Expr>();
        tuple->node = MakeTuple{std::move(items)};
        return tuple;
    };
    // How kex_io:type_keys/1 names a value of the type.
    const auto typeKeys = [&](const std::string& type) {
        std::vector<std::function<ExprPtr()>> keys;
        if (traitOwners.count(type)) {
            keys.push_back([] { return lit(LitKind::Atom, "_"); });
            return keys;
        }
        // The type itself, as `T.name` passes it.
        keys.push_back([type] { return lit(LitKind::Atom, type); });
        if (const auto tags = typeVariantTags.find(type); tags != typeVariantTags.end()) {
            for (const auto& tag : tags->second) {
                const auto own = typeVariantArity.find({type, tag});
                const auto known = variantArity.find(tag);
                const int arity = own != typeVariantArity.end() ? own->second
                                  : known != variantArity.end() ? known->second
                                                                : 0;
                keys.push_back([this, tag, arity] {
                    auto shape = std::make_unique<Expr>();
                    shape->node = MakeTuple{two(lit(LitKind::Atom, tag), litInt(arity))};
                    return shape;
                });
            }
        }
        return keys;
    };
    // The module each emitted function ends up in, by its path.
    const auto moduleOf = [&](const std::string& path) {
        return path.empty() ? moduleName : names::moduleAtom(path);
    };
    for (const auto& [function, paths] : makeFunctionPaths) {
        const auto& [type, name] = function;
        if (!traitClaimants.contains(type)) {
            continue;
        }
        const auto own = mangleReceiverImplementation(name, type);
        // By the arity a call is written with: a foul one takes the context too.
        std::map<int, int> arities;
        for (const auto& emitted : functions) {
            if (emitted.dictionaryTraits.empty() && (emitted.name == own || emitted.name == name)) {
                arities.emplace(
                    emitted.arity - (emitted.hasCapabilityContext ? 1 : 0), emitted.arity);
            }
        }
        for (const auto& [written, arity] : arities) {
            for (const auto& key : typeKeys(type)) {
                std::vector<ExprPtr> modules;
                for (const auto& path : paths) {
                    modules.push_back(lit(LitKind::Atom, moduleOf(path)));
                }
                // An inherited default is emitted in the unit's own module.
                if (!paths.contains("")) {
                    modules.push_back(lit(LitKind::Atom, moduleName));
                }
                auto list = std::make_unique<Expr>();
                list->node = MakeList{std::move(modules), std::nullopt};
                std::vector<ExprPtr> found;
                found.push_back(std::move(list));
                found.push_back(lit(LitKind::Atom, own));
                found.push_back(litInt(arity));
                std::vector<ExprPtr> entryKey;
                entryKey.push_back(key());
                entryKey.push_back(lit(LitKind::Atom, name));
                entryKey.push_back(litInt(written));
                entries.push_back(
                    tupleOf(two(tupleOf(std::move(entryKey)), tupleOf(std::move(found)))));
            }
        }
    }
    return entries;
}

auto Lowering::valueShapes(const std::string& moduleName, const std::vector<FunDef>& functions)
    const -> std::vector<ValueShape> {
    std::vector<ValueShape> shapes;
    std::set<std::string> emitted;
    for (const auto& function : functions) {
        emitted.insert(function.name);
    }
    std::map<std::string, std::map<std::string, ValueShape::Function>> byType;
    for (const auto& [declared, paths] : makeFunctionPaths) {
        const auto& [type, name] = declared;
        // The only one of its name in a module has the name itself.
        const auto own = mangleReceiverImplementation(name, type);
        ValueShape::Function function{emitted.contains(own) ? own : name, {}};
        for (const auto& path : paths) {
            function.modules.push_back(path.empty() ? moduleName : names::moduleAtom(path));
        }
        // A trait's default is emitted in the unit's own module.
        if (!paths.contains("")) {
            function.modules.push_back(moduleName);
        }
        byType[type].emplace(name, std::move(function));
    }
    const auto add = [&](const std::string& type, ValueShape shape) {
        shape.owner = type;
        shape.functions = byType[type];
        shapes.push_back(std::move(shape));
    };
    for (const auto& [record, layout] : recordLayouts) {
        std::vector<std::string> fields;
        for (const auto& field : layout) {
            fields.push_back(field.name);
        }
        const auto arity = static_cast<int>(fields.size());
        ValueShape shape{record, arity, record, record, {}, std::move(fields), {}, {}, {}, {}};
        for (const auto& field : layout) {
            shape.types.push_back(field.type);
            shape.defaulted.push_back(field.hasDefault);
        }
        const auto& owner = records.at(record).owner;
        shape.defaultsModule =
            owner.empty() || lowersPrelude ? moduleName : names::moduleAtom(owner);
        add(record, std::move(shape));
    }
    for (const auto& constructor : declaredConstructors) {
        add(constructor.type, {constructor.tag,
                               constructor.arity,
                               constructor.typeName,
                               constructor.name,
                               {},
                               std::nullopt,
                               {},
                               constructor.argTypes,
                               {},
                               {}});
    }
    return shapes;
}

auto Lowering::registryOf(
    const std::string& moduleName, const BuiltTags& built, const std::vector<FunDef>& functions)
    -> ExprPtr {
    // A type this module declares answers for how its values show; one it
    // extends or only builds values of is answered for under `built`, which
    // the runtime keeps only where the declaring module has said nothing. The
    // two may spell the type's name apart, and which loaded last decided
    // which a value showed. Functions are owned by the modules that declare or
    // extend a type.
    const auto declaresRecord = [&](const std::string& name) {
        return !externalRecordNames.count(name) || localRecordNames.count(name);
    };
    const auto ownsRecord = [&](const std::string& name) {
        return declaresRecord(name) || localTypeModules.count(name);
    };
    const auto registersRecord = [&](const std::string& name) {
        return ownsRecord(name) || built.tuples.count(name);
    };
    const auto declaresVariant = [&](const std::string& tag) {
        return variantTagSet.count(tag) > 0;
    };
    const auto ownsVariant = [&](const std::string& tag, const std::string& type) {
        return declaresVariant(tag) || localTypeModules.count(type);
    };
    const auto registersVariant = [&](const std::string& tag, const std::string& type) {
        return ownsVariant(tag, type) || built.tuples.count(tag) || built.atoms.count(tag);
    };
    bool anyVariant = !variantArity.empty();
    auto traitFunctions = traitFunctionEntries(moduleName, functions);
    // The program's units this one uses, for the runtime to load before it
    // says no type implements a function (kex_io:load_used_units/0).
    std::set<std::string> usedUnits;
    if (externalModules && !lowersPrelude) {
        for (const auto& used : externalModules->compiledApartModules) {
            if (const auto atom = externalModules->nameToAtom.find(used);
                atom != externalModules->nameToAtom.end() && atom->second != moduleName) {
                usedUnits.insert(atom->second);
            }
        }
    }
    if (records.empty() && !anyVariant && distinctTypes.empty() && traitFunctions.empty() &&
        usedUnits.empty()) {
        return nullptr;
    }
    auto atomLit = [&](const std::string& s) { return lit(LitKind::Atom, s); };
    auto mapFrom = [&](std::vector<ExprPtr> pairs) {
        auto lst = std::make_unique<Expr>();
        lst->node = MakeList{std::move(pairs), std::nullopt};
        return callE(primitives::kMapModule, primitives::kFrom, 1, one(std::move(lst)));
    };
    // Each table this module has entries in, as {Table, #{Key => Entry}}.
    std::vector<ExprPtr> tables;
    std::vector<ExprPtr> builtTables;
    auto addTable = [&](std::vector<ExprPtr>& into, const std::string& table,
                        std::vector<ExprPtr> entries) {
        if (entries.empty()) {
            return;
        }
        auto pair = std::make_unique<Expr>();
        pair->node = MakeTuple{two(atomLit(table), mapFrom(std::move(entries)))};
        into.push_back(std::move(pair));
    };
    addTable(tables, "kex_trait_functions", std::move(traitFunctions));
    std::vector<ExprPtr> unitPairs;
    for (const auto& used : usedUnits) {
        auto pair = std::make_unique<Expr>();
        pair->node = MakeTuple{two(atomLit(used), litBool(true))};
        unitPairs.push_back(std::move(pair));
    }
    addTable(tables, "kex_used_units", std::move(unitPairs));
    std::vector<ExprPtr> recPairs;
    std::vector<ExprPtr> builtRecPairs;
    for (const auto& [name, info] : records) {
        if (!registersRecord(name)) {
            continue;
        }
        std::vector<ExprPtr> fields;
        for (const auto& f : info.fields) {
            fields.push_back(atomLit(f));
        }
        auto fl = std::make_unique<Expr>();
        fl->node = MakeList{std::move(fields), std::nullopt};
        auto t = std::make_unique<Expr>();
        t->node = MakeTuple{two(atomLit(name), std::move(fl))};
        (declaresRecord(name) ? recPairs : builtRecPairs).push_back(std::move(t));
    }
    std::vector<ExprPtr> varPairs;
    std::vector<ExprPtr> builtVarPairs;
    for (const auto& [tag, ar] : variantArity) {
        if (!registersVariant(tag, variantOwner[tag])) {
            continue;
        }
        auto metadata = std::make_unique<Expr>();
        metadata->node = MakeTuple{two(litInt(ar), atomLit(variantOwner[tag]))};
        auto t = std::make_unique<Expr>();
        t->node = MakeTuple{two(atomLit(tag), std::move(metadata))};
        (declaresVariant(tag) ? varPairs : builtVarPairs).push_back(std::move(t));
    }
    // The same metadata keyed by `{Tag, Arity}`, for every shape a tag is
    // declared with. A tag shared by two types (JSON's `InvalidEscape(String,
    // Integer)`, URI's nullary `InvalidEscape`) has one entry above, so the
    // other type's values printed as bare tuples or atoms on BEAM;
    // kex_io:variant_metadata/2 reads these first.
    for (const auto& [shape, owner] : variantShapes) {
        if (!registersVariant(shape.first, owner)) {
            continue;
        }
        auto metadata = std::make_unique<Expr>();
        metadata->node = MakeTuple{two(litInt(shape.second), atomLit(owner))};
        auto key = std::make_unique<Expr>();
        key->node = MakeTuple{two(atomLit(shape.first), litInt(shape.second))};
        auto t = std::make_unique<Expr>();
        t->node = MakeTuple{two(std::move(key), std::move(metadata))};
        (declaresVariant(shape.first) ? varPairs : builtVarPairs).push_back(std::move(t));
    }
    // Which module implements the functions of the records and ADTs defined
    // here. A capability's override branch cannot name a local function —
    // the value replacing it is implemented in another unit — so it
    // dispatches through this registry instead (kexhq/kex#181). The
    // natural-order comparison behind `sort`/`min`/`max` reads the same
    // registry to reach a type's own `compare` (kexhq/kex#283).
    //
    // A type whose functions live in ANOTHER module of this build must name
    // that module: claiming it here sent the dispatch to a function this
    // one never defined, and a capability replaced by a stand-in from an
    // opt-in module died `undef` (kexhq/kex#143). `localTypeModules` holds
    // each make target by its identity, which is what `records` is keyed by.
    //
    // A record with a make block beside its own declaration keeps that
    // module, even when another module of the unit extends it: the prelude's
    // `make Date` (with `compare`) is at the top level, and `Culture`'s
    // `make Date` (with `to`) used to claim Date for `Kex.Culture`, so
    // `[d1, d2].max` found no `compare` there and fell back to term order
    // (kexhq/kex#848).
    auto ownerModuleFor = [&](const std::string& name) {
        if (auto record = records.find(name);
            record != records.end() && localRecordNames.count(name)) {
            auto paths = makePathsByType.find(name);
            if (paths != makePathsByType.end() && paths->second.count(record->second.owner)) {
                return record->second.owner.empty() ? moduleName
                                                    : names::moduleAtom(record->second.owner);
            }
        }
        auto declaring = localTypeModules.find(name);
        if (declaring == localTypeModules.end()) {
            if (auto owner = externalFunctionOwners.find(name);
                owner != externalFunctionOwners.end()) {
                return owner->second;
            }
        }
        return declaring != localTypeModules.end() ? names::moduleAtom(declaring->second)
                                                   : moduleName;
    };
    if (!moduleName.empty() && (!records.empty() || anyVariant)) {
        std::vector<ExprPtr> ownerPairs;
        std::vector<ExprPtr> builtOwnerPairs;
        for (const auto& [name, info] : records) {
            (void)info;
            // A unit compiled apart knows the records of the units below it
            // too. One it neither declares nor has `make` functions for, with
            // no owner named below, is its declaring unit's to register: this
            // unit claiming it made the owner whichever such unit loaded last,
            // and a runtime dispatch then went to a module that only had a
            // copy of its accessors.
            if (!registersRecord(name) ||
                (g_keepDeclaringModulesApart && externalRecordNames.count(name) &&
                 !localTypeModules.count(name) && !externalFunctionOwners.count(name))) {
                continue;
            }
            auto t = std::make_unique<Expr>();
            t->node = MakeTuple{two(atomLit(name), atomLit(ownerModuleFor(name)))};
            (ownsRecord(name) ? ownerPairs : builtOwnerPairs).push_back(std::move(t));
        }
        // An ADT's functions hang off the TYPE, but a value carries the
        // VARIANT's tag — a nullary one is a bare atom, with no tuple to
        // read a type off. Registering each tag against its type's module
        // is what lets a runtime dispatch find `compare` for a `Priority`.
        // A tag that is also a record name keeps the record's entry.
        for (const auto& [tag, ar] : variantArity) {
            (void)ar;
            auto owner = variantOwner.find(tag);
            const auto type = owner == variantOwner.end() ? tag : owner->second;
            if (records.count(tag) || !registersVariant(tag, type)) {
                continue;
            }
            auto t = std::make_unique<Expr>();
            t->node = MakeTuple{two(atomLit(tag), atomLit(ownerModuleFor(type)))};
            (ownsVariant(tag, type) ? ownerPairs : builtOwnerPairs).push_back(std::move(t));
        }
        addTable(tables, "kex_function_owners", std::move(ownerPairs));
        addTable(builtTables, "kex_function_owners", std::move(builtOwnerPairs));
    }
    if (!recordLayouts.empty() || !adtLayouts.empty()) {
        auto binaryLit = [&](const std::string& text) { return lit(LitKind::String, text); };
        auto listOf = [](std::vector<ExprPtr> items) {
            auto list = std::make_unique<Expr>();
            list->node = MakeList{std::move(items), std::nullopt};
            return list;
        };
        auto tupleOf = [](std::vector<ExprPtr> items) {
            auto tuple = std::make_unique<Expr>();
            tuple->node = MakeTuple{std::move(items)};
            return tuple;
        };
        std::vector<ExprPtr> recordEntries;
        for (const auto& [name, fields] : recordLayouts) {
            std::vector<ExprPtr> described;
            const auto info = records.find(name);
            for (size_t i = 0; i < fields.size(); i++) {
                const auto& field = fields[i];
                std::vector<ExprPtr> parts;
                parts.push_back(binaryLit(field.name));
                const auto& type = field.type;
                parts.push_back(typeLiteral(type));
                parts.push_back(litBool(type.name == names::kOptionalType));
                parts.push_back(litBool(field.hasDefault));
                // The default itself, as a fun evaluated only when
                // `Type.construct` needs it (kexhq/kex#487).
                if (info != records.end() && i < info->second.defaults.size() &&
                    info->second.defaults[i]) {
                    Lambda thunk;
                    thunk.body = lowerFieldDefault(info->second, *info->second.defaults[i]);
                    auto fun = std::make_unique<Expr>();
                    fun->node = std::move(thunk);
                    parts.push_back(std::move(fun));
                } else {
                    parts.push_back(atomLit("none"));
                }
                described.push_back(tupleOf(std::move(parts)));
            }
            recordEntries.push_back(tupleOf(two(atomLit(name), listOf(std::move(described)))));
        }
        std::vector<ExprPtr> adtEntries;
        for (const auto& [owner, variants] : adtLayouts) {
            std::vector<ExprPtr> described;
            for (const auto& [name, argTypes, tag] : variants) {
                std::vector<ExprPtr> types;
                for (const auto& type : argTypes) {
                    types.push_back(typeLiteral(type));
                }
                described.push_back(
                    tupleOf(three(binaryLit(name), listOf(std::move(types)), atomLit(tag))));
            }
            adtEntries.push_back(tupleOf(two(atomLit(owner), listOf(std::move(described)))));
        }
        addTable(tables, "kex_record_layouts", std::move(recordEntries));
        addTable(tables, "kex_adt_layouts", std::move(adtEntries));
    }
    if (!distinctTypes.empty()) {
        // What each distinct type is erased to, for code that names one
        // at run time: `.to(UserId)` converts to the backing type, and
        // `Type.of(UserId)` answers with it.
        std::vector<ExprPtr> backings;
        for (const auto& name : distinctTypes) {
            semantic::StructuredType named;
            named.name = name;
            const auto backing = hir->expandDeclared(named);
            if (backing.name == name) {
                continue;
            }
            auto pair = std::make_unique<Expr>();
            pair->node = MakeTuple{two(atomLit(name), typeLiteral(backing))};
            backings.push_back(std::move(pair));
        }
        addTable(tables, "kex_distinct_types", std::move(backings));
    }
    addTable(tables, "kex_display_records", std::move(recPairs));
    addTable(tables, "kex_display_variants", std::move(varPairs));
    addTable(builtTables, "kex_display_records", std::move(builtRecPairs));
    addTable(builtTables, "kex_display_variants", std::move(builtVarPairs));
    if (!builtTables.empty()) {
        auto pair = std::make_unique<Expr>();
        pair->node = MakeTuple{two(atomLit("built"), mapFrom(std::move(builtTables)))};
        tables.push_back(std::move(pair));
    }
    if (tables.empty()) {
        return nullptr;
    }

    return mapFrom(std::move(tables));
}

auto Lowering::makeLet(std::string name, ExprPtr value, ExprPtr body) -> ExprPtr {
    auto e = std::make_unique<Expr>();
    e->node = Let{std::move(name), std::move(value), std::move(body)};
    return e;
}

// A single-clause match binding `pattern` against `subject`, continuing
// with `body` — used for `let (a, b) = expr` destructuring.
// Single-clause destructuring (`let Just(x) = ...`, for-loop item patterns,
// fold state patterns). Every caller treats a non-match as an error, which
// is what the interpreter reports as "pattern mismatch" — so emit that
// explicitly. Without a catch-all the emitted `case` has no fallback, and
// Core Erlang's compiler crashes on the implicit failure with an internal
// error in beam_core_to_ssa rather than producing a runnable module.
auto Lowering::makeMatch1(
    ExprPtr subject, PatternPtr pattern, ExprPtr body, std::optional<ExprPtr> test) -> ExprPtr {
    Match m;
    m.subjects.push_back(std::move(subject));
    MatchClause mc;
    mc.patterns.push_back(std::move(pattern));
    mc.body = std::move(body);
    if (test) {
        mc.guard = std::move(test);
        m.guards = GuardExpansion::Source;
        m.unmatchedAt = faultPrefix();
    }
    m.clauses.push_back(std::move(mc));
    // The value that did not match is part of the fault: what it was is
    // what the reader needs (`let Ok(store) = started(...)` handed an
    // `Error(cannot connect ...)`).
    MatchClause fallback;
    const auto unmatched = fresh("Unmatched");
    auto any = std::make_unique<Pattern>();
    any->kind = PatKind::Var;
    any->name = unmatched;
    fallback.patterns.push_back(std::move(any));
    const auto where = faultPrefix();
    fallback.body = callE(
        runtime::kFunctions, kMismatchFunction, 2,
        two(lit(LitKind::String, where), var(unmatched)));
    m.clauses.push_back(std::move(fallback));
    auto e = std::make_unique<Expr>();
    e->node = std::move(m);
    return e;
}

// Is this IR expression already a `Bool`, so the truthiness test below can
// be skipped? The bool-conditions pass asks the same after the other passes
// have run; both use one answer (passes/bool_conditions.hxx).
auto Lowering::irIsBoolean(const ExprPtr& e) -> bool {
    return e && provenBoolean(*e);
}

// Only `false`, `None` and `()` are falsy; everything else is truthy —
// Crystal semantics, which the tree walker has always implemented. The
// checker demands a Bool condition, so this only matters for unchecked code
// and for predicate blocks. BEAM matched `true`/`false` literally, so
// `if Ok(1)` was a `case_clause` crash and a `find` whose block returned a
// non-Bool died with `bad_filter`.
//
// Done in the SUBJECT rather than as extra clauses because the else branch
// must stay lazy — repeating it under three falsy patterns would either
// duplicate its code or force it to be bound eagerly.
auto Lowering::truthyTest(ExprPtr cond) -> ExprPtr {
    if (irIsBoolean(cond)) {
        return cond;
    }
    std::string cv = fresh("_Truthy");
    auto notEq = [&](const char* atom) {
        return intrin(Op::Neq, two(var(cv), lit(LitKind::Atom, atom)));
    };
    // Both operands are comparisons, so working both out costs nothing.
    auto test = intrin(Op::Both, two(notEq("false"), notEq("None")));
    test = intrin(Op::Both, two(std::move(test), notEq("Kex.Unit")));
    return makeLet(cv, std::move(cond), std::move(test));
}

auto Lowering::matchBool(ExprPtr cond, ExprPtr thenE, ExprPtr elseE) -> ExprPtr {
    Match m;
    m.subjects.push_back(truthyTest(std::move(cond)));
    auto boolPat = [](bool b) {
        auto p = std::make_unique<Pattern>();
        p->kind = PatKind::Lit;
        p->litKind = LitKind::Bool;
        p->litBool = b;
        return p;
    };
    MatchClause t;
    t.patterns.push_back(boolPat(true));
    t.body = std::move(thenE);
    MatchClause f;
    f.patterns.push_back(boolPat(false));
    f.body = std::move(elseE);
    m.clauses.push_back(std::move(t));
    m.clauses.push_back(std::move(f));
    auto e = std::make_unique<Expr>();
    e->node = std::move(m);
    return e;
}

auto Lowering::taggedTuple(const AtomicRef& v, const std::string& tag) -> ExprPtr {
    auto tagged = intrin(Op::Eq, two(fieldGet(v.get(), 1), lit(LitKind::Atom, tag)));
    auto hasTag = matchBool(
        intrin(Op::Gt, two(intrin(Op::TupleSize, one(v.get())), litInt(0))), std::move(tagged),
        litBool(false));
    return matchBool(intrin(Op::IsTuple, one(v.get())), std::move(hasTag), litBool(false));
}

} // namespace kex::ir
