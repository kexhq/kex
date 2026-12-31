// The type of an expression, by kind (TypeChecker::inferExpr): lists, maps, tuples, ranges and records.
#include "typechecker.hxx"
#include "typechecker_internal.hxx"
#include "../common/source_name.hxx"
#include "../common/well_known.hxx"
#include <algorithm>
#include <unordered_set>
#include <utility>

namespace kex::semantic {

using namespace kex::semantic::detail;

auto TypeChecker::inferKind(const ast::Expr&, const ast::ListExpr& node) -> TypePtr {
    const auto expected = std::exchange(m_branchExpectation, nullptr);
    if (node.anyElements) {
        for (const auto& elem : node.elements) {
            if (elem) {
                inferExpr(*elem);
            }
        }
        return Type::list(Type::unknown());
    }
    TypePtr elemType = Type::unknown();
    const int firstOwnVar = m_nextTypeVar;
    std::vector<std::pair<const ast::Expr*, TypePtr>> written;
    const auto* expectedList = expected ? std::get_if<ListType>(&resolve(expected)->kind) : nullptr;
    const auto wantedElement = expectedList ? expectedList->element : nullptr;
    for (const auto& elem : node.elements) {
        if (elem) {
            auto type = inferHolding(*elem, wantedElement);
            written.emplace_back(elem.get(), type);
            elemType = joinElementType(elemType, type, firstOwnVar);
        }
    }
    for (const auto& [element, type] : written) {
        fillBranchHoles(type, elemType, firstOwnVar);
    }
    // An element of a distinct type held as a trait it implements itself (`[Labeled]` holding a
    // `BookId`): what dispatches on it later finds its backing's implementation (§14 item 4).
    if (const auto* wantedList =
            expected ? std::get_if<ListType>(&resolve(expected)->kind) : nullptr) {
        for (const auto& [element, type] : written) {
            if (const auto trait = distinctTraitClash(type, wantedList->element); !trait.empty()) {
                typeMismatch(element->location, wantedList->element, type);
            }
        }
    }
    // Where the list's type is expected (a typed `let`, a declared result), each element is checked
    // against the element type and a wrong one is reported where it is, rather than the whole list
    // as `[Integer | String]` (decision 3). A literal element is left to the literal rules (a
    // Byte's range, a Float).
    if (const auto* wanted =
            expected && !node.rest ? std::get_if<ListType>(&resolve(expected)->kind) : nullptr;
        wanted && isConcreteValue(resolve(wanted->element))) {
        // A literal another rule types: a number where a number is wanted (a Byte's range, an
        // integer literal as a Float).
        const auto literalRule = [&](const ast::Expr& e) {
            const auto* negated = std::get_if<ast::UnaryOp>(&e.kind);
            const ast::Expr& inner = negated && negated->operand ? *negated->operand : e;
            const bool number = std::holds_alternative<ast::IntLiteral>(inner.kind) ||
                                std::holds_alternative<ast::FloatLiteral>(inner.kind);
            return literalCoercesTo(e, wanted->element) ||
                   (number && isNumericType(resolve(wanted->element)));
        };
        bool mismatched = false;
        for (const auto& [element, type] : written) {
            const auto actual = resolve(type);
            if (literalRule(*element) || !isConcreteValue(actual) ||
                argMatchesParam(actual, wanted->element)) {
                continue;
            }
            typeMismatch(element->location, wanted->element, actual);
            mismatched = true;
        }
        if (mismatched) {
            return expected;
        }
    }
    // `[x | rest]`: the tail is a list of the same elements.
    if (node.rest && *node.rest) {
        const auto open = [](const TypePtr& type) { return isUndetermined(type); };
        const auto rest = resolve(inferExpr(**node.rest));
        if (const auto* list = std::get_if<ListType>(&rest->kind)) {
            const auto element = resolve(list->element);
            if (open(elemType)) {
                elemType = element;
            } else if (
                !open(element) && !argMatchesParam(element, elemType) &&
                !argMatchesParam(elemType, element)) {
                error(
                    diag::Code::ListTailElementMismatch, (*node.rest)->location,
                    {{"element", typeToString(elemType)}, {"actual", typeToString(rest)}});
            }
        } else if (!open(rest)) {
            error(
                diag::Code::ListTailNotList, (*node.rest)->location,
                {{"actual", typeToString(rest)}});
        }
    }
    return Type::list(elemType);
}

auto TypeChecker::inferKind(const ast::Expr&, const ast::MapExpr& node) -> TypePtr {
    // Keys and values of different types join into their union, as a list's elements do: `{ "ada":
    // 36, "bob": "old" }` is a `{String: Integer | String}`, so reading `"bob"` as an Integer is an
    // error. They widened to `Any` before, which let it through (kexhq/kex#771). A map keyed by
    // atoms is no exception: `{ host: "localhost", port: 8080 }` took its first value's type, a
    // `{Atom: String}`, so reading `:port` with an Integer default, or putting an Integer there,
    // was rejected. A serving slot's `{ new, reply: new.count }` is recognised by its keys, not its
    // type. A spread brings the spread map's keys and values.
    const auto expected = std::exchange(m_branchExpectation, nullptr);
    const auto* expectedMap = expected ? std::get_if<MapType>(&resolve(expected)->kind) : nullptr;
    const auto wantedValue = expectedMap ? expectedMap->value : nullptr;
    TypePtr keyType = Type::unknown();
    TypePtr valueType = Type::unknown();
    const int firstOwnVar = m_nextTypeVar;
    for (const auto& entry : node.entries) {
        if (entry.key) {
            keyType = joinElementType(keyType, inferExpr(*entry.key), firstOwnVar);
        }
        if (!entry.value) {
            continue;
        }
        auto value = inferHolding(*entry.value, entry.spread ? nullptr : wantedValue);
        if (entry.spread) {
            if (const auto* spread = std::get_if<MapType>(&resolve(value)->kind)) {
                keyType = joinElementType(keyType, spread->key, firstOwnVar);
                valueType = joinElementType(valueType, spread->value, firstOwnVar);
            }
            continue;
        }
        valueType = joinElementType(valueType, value, firstOwnVar);
    }
    return Type::map(keyType, valueType);
}

auto TypeChecker::inferKind(const ast::Expr&, const ast::TupleExpr& node) -> TypePtr {
    const auto expected = std::exchange(m_branchExpectation, nullptr);
    const auto* expectedTuple =
        expected ? std::get_if<TupleType>(&resolve(expected)->kind) : nullptr;
    const bool sameSize = expectedTuple && expectedTuple->elements.size() == node.elements.size();
    std::vector<TypePtr> types;
    for (const auto& elem : node.elements) {
        const auto wanted = sameSize ? expectedTuple->elements[types.size()] : nullptr;
        types.push_back(elem ? inferHolding(*elem, wanted) : Type::unknown());
    }
    return Type::tuple(std::move(types));
}

auto TypeChecker::inferKind(const ast::Expr& expr, const ast::RangeExpr& node) -> TypePtr {
    auto startType = node.start ? resolve(inferExpr(*node.start)) : Type::unknown();
    auto endType = node.end ? resolve(inferExpr(*node.end)) : Type::unknown();
    const auto elementType = [](const TypePtr& bound) -> TypePtr {
        if (std::holds_alternative<SizedFloatType>(bound->kind)) {
            return Type::float64();
        }
        if (std::holds_alternative<SizedIntType>(bound->kind)) {
            return Type::integer();
        }
        if (auto* primitive = std::get_if<PrimitiveType>(&bound->kind)) {
            if (primitive->kind == PrimitiveType::Char) {
                return Type::charT();
            }
            if (primitive->kind == PrimitiveType::Integer) {
                return Type::integer();
            }
        }
        return nullptr;
    };
    auto startElement = elementType(startType);
    auto endElement = elementType(endType);
    const auto unresolved = [](const TypePtr& bound) { return isUndetermined(bound); };
    if ((!startElement && !unresolved(startType)) || (!endElement && !unresolved(endType))) {
        error(diag::Code::RangeEndpointType, expr.location);
    } else if (startElement && endElement && !typesEqual(startElement, endElement)) {
        error(diag::Code::RangeEndpointsDiffer, expr.location);
    }
    return Type::named("Range", {startElement ? startElement : Type::integer()});
}

auto TypeChecker::inferKind(const ast::Expr&, const ast::SpreadExpr& node) -> TypePtr {
    // `[...xs.map(~double), 99]`: the spread value is checked like any other, and in a list it
    // stands for its elements.
    auto spread = node.inner ? resolve(inferExpr(*node.inner)) : Type::unknown();
    if (const auto* list = std::get_if<ListType>(&spread->kind)) {
        return list->element;
    }
    // Any other value went in as one element, or failed on BEAM (kexhq/kex#1617).
    if (!isUndetermined(spread) && !maySpread(spread)) {
        const auto* named = std::get_if<NamedType>(&spread->kind);
        errorOnce(
            named && named->name == kex::names::kRangeType ? diag::Code::ListSpreadOfRange
                                                           : diag::Code::ListSpreadNotList,
            node.inner->location, {{"type", typeToString(spread)}});
    }
    return Type::unknown();
}

auto TypeChecker::inferKind(const ast::Expr& expr, const ast::RecordConstruction& node) -> TypePtr {
    // Check each value against the field's DECLARED type. Without this, `User { name: 42 }` on
    // `name : String` was accepted and only surfaced later — or not at all.
    std::string sourceName = node.typeName;
    TypePtr contextualRecordType;
    if (sourceName == names::kThisType || sourceName == kex::names::kNewType) {
        if (!m_inMakeBlock || !m_currentMakeType) {
            error(diag::Code::ThisConstructionOutsideMake, expr.location, {{"name", sourceName}});
            return Type::unknown();
        }
        auto receiver = resolve(m_currentMakeType);
        auto* named = std::get_if<NamedType>(&receiver->kind);
        if (!named || !(findRecordFields(*named) != m_recordFields.end())) {
            error(diag::Code::ThisConstructionNeedsRecord, expr.location, {{"name", sourceName}});
            return Type::unknown();
        }
        sourceName = named->name;
        contextualRecordType = receiver;
    }
    // Two imported modules each declare it. Modules compiled apart list no types a `using` could
    // compare (reportAmbiguousImports), so the last one was built without a word (kexhq/kex#447).
    if (const auto modules =
            contextualRecordType ? std::nullopt : ambiguousRecordImport(sourceName)) {
        error(
            diag::Code::AmbiguousImportedName, expr.location,
            {{"name", sourceName}, {"first", modules->first}, {"second", modules->second}});
        return Type::unknown();
    }
    auto recordName = resolveRecordName(sourceName);
    // `OtherGreeter { … }` for `type OtherGreeter = Greet` builds a Greet, as the annotation
    // `OtherGreeter` already means one (kexhq/kex#891). An alias applying arguments (`type IntBox =
    // Box<Integer>`) fixes them for the values to be checked against.
    std::vector<TypePtr> aliasArgs;
    std::optional<DistinctRecord> distinct;
    std::vector<TypePtr> distinctSlots;
    if (!contextualRecordType && !m_recordFields.count(recordName) &&
        !(m_importedInterfaces && m_importedInterfaces->recordArities.count(recordName))) {
        auto aliased = recordThroughAlias(sourceName);
        if (!aliased && recordName != sourceName) {
            aliased = recordThroughAlias(recordName);
        }
        // `PublicKey { … }` for `distinct type PublicKey = Key` builds a Key, typed PublicKey: the
        // distinct type is erased at run time, so the value is the record.
        if (!aliased) {
            distinct = distinctOverRecord(sourceName);
            if (distinct) {
                aliased = distinct->record;
            }
        }
        if (aliased) {
            const auto& target = std::get<NamedType>(aliased->kind);
            recordName = target.name;
            aliasArgs = target.typeArgs;
        }
        // A slot the distinct type leaves to its own parameter is the record's own slot while the
        // values are checked; the parameter is read back from it for the result.
        if (distinct) {
            distinctSlots = aliasArgs;
            for (size_t i = 0; i < aliasArgs.size(); ++i) {
                if (std::holds_alternative<TypeVar>(aliasArgs[i]->kind)) {
                    aliasArgs[i] = Type::genericLetter(-static_cast<int>(i + 1));
                }
            }
        }
    }
    // Naming a qualified record is a reference to its MODULE: the record's `make` block and field
    // defaults live in that source, and on BEAM the module has to be in the build at all
    // (kexhq/kex#143). The module is the qualifier, not the record — inserting `Mock.Files` here
    // put a type name into a list of modules to compile.
    if (auto dot = recordName.rfind('.'); dot != std::string::npos) {
        m_referencedModules.insert(recordName.substr(0, dot));
    }
    auto record = m_recordFields.find(recordName);
    bool hasSpread = node.typeName == kex::names::kNewType;
    std::unordered_set<std::string> supplied;
    // Type arguments recovered from the values, slot by slot.
    std::unordered_map<int, TypePtr> typeParamSlots;
    const auto joinSlot = [&](const TypePtr& held, const TypePtr& next) {
        return joinBranchType(held, next);
    };
    // The alias's arguments come first, and the fields are checked against them.
    for (size_t i = 0; i < aliasArgs.size(); ++i) {
        bindRecordTypeParams(
            Type::genericLetter(-static_cast<int>(i + 1)), aliasArgs[i], typeParamSlots, joinSlot);
    }
    for (const auto& entry : node.fields) {
        const auto& fieldName = entry.name;
        const auto& val = entry.value;
        if (!val) {
            continue;
        }
        // A field's declared type is what its value is written for: a block there takes what the
        // field says it takes (`Deps { fetch: { |u| 7 + u } }` for `fetch : String -> String` adds
        // a String to 7).
        TypePtr fieldExpectation;
        if (!entry.spread && record != m_recordFields.end() && holdsFunction(*val)) {
            if (const auto field = record->second.find(fieldName); field != record->second.end()) {
                fieldExpectation = aliasArgs.empty()
                                       ? field->second
                                       : substituteInterfaceGenerics(field->second, aliasArgs);
            }
        }
        const auto outerExpectation = std::exchange(m_branchExpectation, fieldExpectation);
        auto valueType = resolve(inferExpr(*val));
        m_branchExpectation = outerExpectation;
        if (entry.spread) {
            hasSpread = true;
            // `Box { ...other, items: … }` keeps whatever `other` already pinned for the slots the
            // new fields don't.
            if (auto* spreadNamed = std::get_if<NamedType>(&valueType->kind)) {
                for (size_t i = 0; i < spreadNamed->typeArgs.size(); ++i) {
                    bindRecordTypeParams(
                        Type::genericLetter(-static_cast<int>(i + 1)), spreadNamed->typeArgs[i],
                        typeParamSlots, joinSlot);
                }
            }
            if (!containsOpenType(valueType) &&
                !argMatchesParam(valueType, Type::named(recordName))) {
                error(
                    diag::Code::RecordSpreadMismatch, val->location,
                    {{"record", sourceName}, {"actual", typeToString(valueType)}});
            }
            continue;
        }
        supplied.insert(fieldName);
        // A capture given to a field of a foul function type (`Route`'s `handler : Handler`) may
        // name a foul function (#640).
        if (record != m_recordFields.end()) {
            if (const auto field = record->second.find(fieldName); field != record->second.end()) {
                noteCaptureFlow(val.get(), field->second);
            }
        } else if (m_importedInterfaces) {
            if (const auto imported = m_importedInterfaces->recordFields.find(recordName);
                imported != m_importedInterfaces->recordFields.end()) {
                if (const auto field = imported->second.find(fieldName);
                    field != imported->second.end()) {
                    noteCaptureFlow(val.get(), field->second);
                }
            }
        }
        if (record == m_recordFields.end()) {
            continue;
        }
        auto declared = record->second.find(fieldName);
        // For tooling: the field this key names, of the record the checker resolved the
        // construction to.
        if (m_recordsNames && entry.keyLocation.line > 0 && declared != record->second.end()) {
            m_recordKeys.push_back({entry.keyLocation, recordName, fieldName, declared->second});
        }
        // An unknown field name used to be skipped, which made a renamed field silently absorb the
        // old spelling: the interpreter stored `zebra:` on a record with no such field and `.zebra`
        // read it straight back, while BEAM only failed at runtime with "Undefined function:
        // zebra". Renaming a field therefore broke callers with no diagnostic at all. The pattern
        // side has always checked this (see checkPatternArity); construction just never did.
        if (declared == record->second.end()) {
            // List the layout: on a rename or a typo the useful question is immediately "then what
            // ARE the fields?". Sorted so the message is stable — m_recordFields is a hash map.
            std::vector<std::string> available;
            available.reserve(record->second.size());
            for (const auto& [known, _] : record->second) {
                available.push_back(known);
            }
            std::sort(available.begin(), available.end());
            std::string layout;
            for (std::size_t i = 0; i < available.size(); i++) {
                if (i) {
                    layout += ", ";
                }
                layout += available[i];
            }
            if (layout.empty()) {
                error(
                    diag::Code::RecordHasNoFieldsAtAll, val->location,
                    {{"record", sourceName}, {"field", fieldName}});
            } else {
                error(
                    diag::Code::RecordHasNoFieldListed, val->location,
                    {{"record", sourceName}, {"field", fieldName}, {"fields", layout}});
            }
            continue;
        }
        auto expected = resolve(
            aliasArgs.empty() ? declared->second
                              : substituteInterfaceGenerics(declared->second, aliasArgs));
        bindRecordTypeParams(expected, valueType, typeParamSlots, joinSlot);
        // A field written `Float` is a bound, so open: the note comes first (decision 2: `Point {
        // x: 2 }` builds a Float).
        settleLiterals(*val, expected);
        // Stay quiet where either side is open ANYWHERE inside it: a type variable, a type the
        // checker could not pin down, or a trait constraint, which names a set rather than a
        // concrete type. Two cases this must not reject: `make Integer do … Duration { seconds:
        // this * 1.0 }` infers `Number` for the value, and a `Map<Any, String>` field takes `{"k":
        // "v"}` — there the openness is nested, not at the top.
        if (containsOpenType(valueType) || containsOpenType(expected)) {
            continue;
        }
        if (!argMatchesParam(valueType, expected) && !literalCoercesTo(*val, expected)) {
            error(
                diag::Code::RecordFieldMismatch, val->location,
                {{"record", sourceName},
                 {"field", fieldName},
                 {"expected", typeToString(expected)},
                 {"actual", typeToString(valueType)}});
        }
    }
    if (!hasSpread) {
        std::vector<std::string> missing;
        for (const auto& required : m_requiredRecordFields[recordName]) {
            if (!supplied.count(required)) {
                missing.push_back(required);
            }
        }
        std::sort(missing.begin(), missing.end());
        if (!missing.empty()) {
            std::string names;
            for (std::size_t i = 0; i < missing.size(); ++i) {
                if (i) {
                    names += ", ";
                }
                names += "`" + missing[i] + "`";
            }
            error(
                missing.size() == 1 ? diag::Code::MissingMandatoryField
                                    : diag::Code::MissingMandatoryFields,
                expr.location, {{"fields", names}, {"record", sourceName}});
        }
    }
    // `recordName` is `node.typeName` itself when no declaration was found, so the resolved
    // identity is always the right answer here: a literal must have the same type name that
    // annotations mentioning the same record resolve to.
    if (contextualRecordType) {
        return contextualRecordType;
    }
    // `Crew {}` with no `Crew` declared is a typo or a missing declaration, not a record:
    // unchecked, the walker made an empty record and BEAM a bare `:Crew` atom.
    if (record == m_recordFields.end() &&
        !(m_importedInterfaces && m_importedInterfaces->recordArities.count(recordName))) {
        error(diag::Code::UnknownRecordType, expr.location, {{"record", sourceName}});
        return Type::unknown();
    }
    // A generic record's literal has to carry its arguments, or the value can never flow back into
    // anything that names them: `Box { items: [1, 2, 3] }` is a `Box<Integer>`, and only that
    // spelling matches a `Box<A>` receiver or reads `.items` back as `[Integer]` (kexhq/kex#203).
    // Slots no field pinned stay open, which is what `Box { items: [] }` deserves.
    m_constructedRecords[&expr] = recordName;
    const size_t paramCount =
        record == m_recordFields.end() ? 0 : recordTypeParamCount(record->second);
    std::vector<TypePtr> typeArgs(paramCount, Type::unknown());
    for (const auto& [slot, bound] : typeParamSlots) {
        const auto index = static_cast<size_t>(-slot - 1);
        if (index < typeArgs.size()) {
            typeArgs[index] = bound;
        }
    }
    if (distinct) {
        // Each of the distinct type's parameters is what the record's slot it is written in was
        // filled with: `Tagged { items: [1] }` for `distinct type Tagged<A> = Box<A>` is a
        // `Tagged<Integer>`.
        std::vector<TypePtr> distinctArgs(distinct->typeParamCount, Type::unknown());
        for (size_t i = 0; i < distinctSlots.size() && i < typeArgs.size(); ++i) {
            const auto* letter = std::get_if<TypeVar>(&distinctSlots[i]->kind);
            if (!letter || letter->id >= 0) {
                continue;
            }
            const auto index = static_cast<size_t>(-letter->id - 1);
            if (index < distinctArgs.size()) {
                distinctArgs[index] = typeArgs[i];
            }
        }
        return Type::named(distinct->distinctName, std::move(distinctArgs));
    }
    // A literal names the program's own record when it has one of a prelude record's name.
    if (paramCount == 0) {
        return ownType(Type::named(recordName));
    }
    return ownType(Type::named(recordName, std::move(typeArgs)));
}

} // namespace kex::semantic
