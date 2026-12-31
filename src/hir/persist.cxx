#include "persist.hxx"

#include "../ast/walk.hxx"
#include "../beam/etf.hxx"
#include "../beam/interface_cache.hxx"
#include "../common/signature_params.hxx"
#include "../common/type_def_utils.hxx"

namespace kex::hir {

namespace {

using beam::SaxReader;
using beam::Term;
using beam::TermPtr;

constexpr int kMagic = 0x4b584852; // "KXHR"
// Bump with any change to the shape below.
constexpr int kVersion = 21;
// How many parts the saved tuple has, the four of its header included.
constexpr std::size_t kParts = 19;

auto none() -> TermPtr {
    return Term::atom("none");
}

auto structuredToTerm(const semantic::StructuredType& type) -> TermPtr {
    std::vector<TermPtr> args;
    for (const auto& arg : type.args) {
        args.push_back(structuredToTerm(arg));
    }
    return Term::tuple(
        {Term::binary(type.name), Term::list(std::move(args)), Term::boolean(type.pure)});
}

auto structuredFromSax(SaxReader& sax) -> semantic::StructuredType {
    beam::ensureStackForDecoding();
    sax.beginTuple();
    semantic::StructuredType type;
    type.name = sax.readBinary();
    const auto count = sax.beginList();
    for (size_t i = 0; i < count; ++i) {
        type.args.push_back(structuredFromSax(sax));
    }
    sax.endList();
    type.pure = sax.readBool();
    return type;
}

auto targetToTerm(const Target& target) -> TermPtr {
    return Term::tuple(
        {Term::integer(static_cast<int64_t>(target.kind)), Term::binary(target.module),
         Term::binary(target.function), Term::integer(target.arity), Term::binary(target.owner),
         Term::boolean(target.servingCast), Term::integer(static_cast<int64_t>(target.operands)),
         Term::boolean(target.negated), Term::boolean(target.onThis),
         Term::boolean(target.servingRefusable), Term::boolean(target.servingSlot),
         Term::boolean(target.swapped), Term::binary(target.receiverHead)});
}

auto targetFromSax(SaxReader& sax) -> Target {
    sax.beginTuple();
    Target target;
    target.kind = static_cast<TargetKind>(sax.readInt());
    target.module = sax.readBinary();
    target.function = sax.readBinary();
    target.arity = static_cast<int>(sax.readInt());
    target.owner = sax.readBinary();
    target.servingCast = sax.readBool();
    target.operands = static_cast<semantic::BuiltinOperands>(sax.readInt());
    target.negated = sax.readBool();
    target.onThis = sax.readBool();
    target.servingRefusable = sax.readBool();
    target.servingSlot = sax.readBool();
    target.swapped = sax.readBool();
    target.receiverHead = sax.readBinary();
    return target;
}

// The DotCall a `Type.of` answer is keyed by, inside its expression.
auto dotCallOf(const ast::Expr& expr) -> const ast::DotCall* {
    return std::get_if<ast::DotCall>(&expr.kind);
}

// Every `make` block of the program, in one fixed order: what persisted
// inherited defaults are keyed by.
template <typename Items>
auto collectMakes(const Items& items, std::vector<const ast::MakeDef*>& makes) -> void {
    for (const auto& item : items) {
        std::visit(
            [&](const auto& node) {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, std::unique_ptr<ast::MakeDef>>) {
                    if (node) {
                        makes.push_back(node.get());
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<ast::ModuleDef>>) {
                    if (node) {
                        collectMakes(node->body, makes);
                    }
                } else if constexpr (
                    std::is_same_v<T, std::unique_ptr<ast::VisibilityBlock>> ||
                    std::is_same_v<T, std::unique_ptr<ast::CompiledBlock>>) {
                    if (node) {
                        collectMakes(node->items, makes);
                    }
                }
            },
            item);
    }
}

auto makesOf(const ast::Program& program) -> std::vector<const ast::MakeDef*> {
    std::vector<const ast::MakeDef*> makes;
    collectMakes(program.items, makes);
    return makes;
}

// Every pattern of the program, nested ones included, in one fixed order:
// what persisted pattern answers are keyed by. Function and main-block
// parameters and function-level rescue arms first, then each expression's
// own, in `order`.
auto patternsOf(const ast::Program& program, const std::vector<const ast::Expr*>& order)
    -> std::vector<const ast::Pattern*> {
    std::vector<const ast::Pattern*> patterns;
    const auto add = [&](const ast::Pattern& pattern) {
        ast::forEachSubPattern(
            pattern, [&](const ast::Pattern& nested) { patterns.push_back(&nested); });
    };
    const auto params = [&](const std::vector<ast::Param>& list) {
        for (const auto& param : list) {
            if (param.pattern && *param.pattern) {
                add(**param.pattern);
            }
        }
    };
    ast::forEachFunction(program, [&](const ast::FunctionDef& function) {
        for (const auto& clause : function.clauses) {
            params(clause.params);
            if (clause.rescue) {
                for (const auto& arm : clause.rescue->clauses) {
                    for (const auto& pattern : arm.patterns) {
                        if (pattern) {
                            add(*pattern);
                        }
                    }
                }
            }
        }
    });
    for (const auto& item : program.items) {
        if (const auto* main = std::get_if<std::unique_ptr<ast::MainBlock>>(&item); main && *main) {
            params((*main)->params);
        }
    }
    for (const auto* expr : order) {
        ast::forEachOwnedPattern(*expr, add);
    }
    return patterns;
}

// Every named parameter of the program, in one fixed order: what persisted
// parameter types are keyed by. Function clauses' first, then main blocks'.
auto paramsOf(const ast::Program& program) -> std::vector<const ast::Param*> {
    std::vector<const ast::Param*> params;
    const auto add = [&](const std::vector<ast::Param>& list) {
        for (const auto& param : list) {
            params.push_back(&param);
        }
    };
    ast::forEachFunction(program, [&](const ast::FunctionDef& function) {
        for (const auto& clause : function.clauses) {
            add(clause.params);
        }
    });
    for (const auto& item : program.items) {
        if (const auto* main = std::get_if<std::unique_ptr<ast::MainBlock>>(&item); main && *main) {
            add((*main)->params);
        }
    }
    return params;
}

// Every function clause of the program, in the same order.
// The types a value is tested against: what the parameters and the type
// patterns write, in the same order.
auto testedTypesOf(
    const std::vector<const ast::Param*>& params, const std::vector<const ast::Pattern*>& patterns)
    -> std::vector<const ast::TypeExpr*> {
    std::vector<const ast::TypeExpr*> types;
    for (const auto* param : params) {
        if (const auto* type = dispatchParamType(*param)) {
            types.push_back(type);
        }
    }
    for (const auto* pattern : patterns) {
        if (const auto* typed = std::get_if<ast::TypePattern>(&pattern->kind);
            typed && typed->type) {
            types.push_back(&*typed->type);
        }
    }
    return types;
}

auto encodeValueTest(const semantic::ValueTest& test) -> TermPtr {
    std::vector<TermPtr> members;
    for (const auto& member : test.members) {
        members.push_back(encodeValueTest(*member));
    }
    std::vector<TermPtr> fields;
    for (const auto& field : test.fields) {
        fields.push_back(Term::binary(field));
    }
    return Term::tuple(
        {Term::integer(static_cast<int64_t>(test.kind)), Term::binary(test.name),
         Term::binary(test.label), Term::integer(static_cast<int64_t>(test.bits)),
         Term::integer(static_cast<int64_t>(test.isSigned)),
         Term::integer(static_cast<int64_t>(test.inModule)),
         Term::integer(static_cast<int64_t>(test.settled)), Term::integer(test.arity),
         Term::list(std::move(fields)), Term::list(std::move(members))});
}

auto decodeValueTest(SaxReader& sax) -> semantic::ValueTestPtr {
    sax.beginTuple();
    semantic::ValueTest test;
    test.kind = static_cast<semantic::ValueTestKind>(sax.readInt());
    test.name = sax.readBinary();
    test.label = sax.readBinary();
    test.bits = static_cast<int>(sax.readInt());
    test.isSigned = sax.readInt() != 0;
    test.inModule = sax.readInt() != 0;
    test.settled = sax.readInt() != 0;
    test.arity = sax.readInt();
    const auto fields = sax.beginList();
    for (size_t i = 0; i < fields; ++i) {
        test.fields.push_back(sax.readBinary());
    }
    sax.endList();
    const auto members = sax.beginList();
    for (size_t i = 0; i < members; ++i) {
        test.members.push_back(decodeValueTest(sax));
    }
    sax.endList();
    return std::make_shared<const semantic::ValueTest>(std::move(test));
}

auto functionsOf(const ast::Program& program) -> std::vector<const ast::FunctionDef*> {
    std::vector<const ast::FunctionDef*> functions;
    ast::forEachFunction(
        program, [&](const ast::FunctionDef& function) { functions.push_back(&function); });
    return functions;
}

auto clausesOf(const ast::Program& program) -> std::vector<const ast::FunctionClause*> {
    std::vector<const ast::FunctionClause*> clauses;
    ast::forEachFunction(program, [&](const ast::FunctionDef& function) {
        for (const auto& clause : function.clauses) {
            clauses.push_back(&clause);
        }
    });
    return clauses;
}

} // namespace

auto nodeOrder(const ast::Program& program) -> std::vector<const ast::Expr*> {
    std::vector<const ast::Expr*> order;
    const auto visit = [&](const auto& self, const ast::Expr& expr) -> void {
        order.push_back(&expr);
        ast::forEachChild(expr, [&](const ast::ExprPtr& child) {
            if (child) {
                self(self, *child);
            }
        });
    };
    ast::forEachBodyExpr(program, [&](const ast::Expr& expr) { visit(visit, expr); });
    // What a pattern that may name a constant reads, after every other.
    for (const auto* pattern : patternsOf(program, order)) {
        if (const auto* named = std::get_if<ast::ConstructorPattern>(&pattern->kind);
            named && named->value) {
            visit(visit, *named->value);
        }
    }
    return order;
}

// Every `type` declaration of the program, in source order.
auto typeDefsOf(const ast::Program& program) -> std::vector<const ast::TypeDef*> {
    std::vector<const ast::TypeDef*> types;
    kex::forEachTypeDef(program.items, [&](const ast::TypeDef& type, const std::string&) {
        types.push_back(&type);
    });
    return types;
}

auto save(
    const Program& program, const ast::Program& ast, const std::vector<const ast::Expr*>& order)
    -> std::vector<uint8_t> {
    std::vector<TermPtr> entries;
    for (std::size_t i = 0; i < order.size(); ++i) {
        const auto& expr = *order[i];
        const auto& target = program.targetOf(expr);
        const auto type = program.typeOf(expr);
        const auto* call = dotCallOf(expr);
        const auto* answer = call ? program.typeOfAnswer(*call) : nullptr;
        const auto* selected = program.selectedSignatureOf(expr);
        const auto* shown = program.shownThroughOf(expr);
        if (target.kind == TargetKind::Undecided && !type && !answer && !selected && !shown) {
            continue;
        }
        std::vector<TermPtr> shownTerms;
        if (shown) {
            for (const auto& [position, typeName] : *shown) {
                shownTerms.push_back(
                    Term::tuple(
                        {Term::integer(static_cast<int64_t>(position)), Term::binary(typeName)}));
            }
        }
        entries.push_back(
            Term::tuple({
                Term::integer(static_cast<int64_t>(i)),
                target.kind == TargetKind::Undecided ? none() : targetToTerm(target),
                beam::encodeSemanticType(type),
                answer
                    ? Term::tuple(
                          {structuredToTerm(answer->type), Term::boolean(answer->evaluateArgument)})
                    : none(),
                selected ? beam::encodeSignature(*selected) : none(),
                Term::list(std::move(shownTerms)),
            }));
    }
    // Each `make` block's inherited trait defaults, by their positions.
    const auto makes = makesOf(ast);
    std::vector<TermPtr> inherited;
    for (std::size_t i = 0; i < makes.size(); ++i) {
        const auto* defaults = program.inheritedDefaultsOf(*makes[i]);
        if (!defaults) {
            continue;
        }
        std::vector<TermPtr> names;
        for (const auto& inheritedDefault : *defaults) {
            names.push_back(
                Term::tuple(
                    {Term::binary(inheritedDefault.trait), Term::binary(inheritedDefault.name)}));
        }
        inherited.push_back(
            Term::tuple({Term::integer(static_cast<int64_t>(i)), Term::list(std::move(names))}));
    }
    // The types each `make` block is for, by its position.
    std::vector<TermPtr> targets;
    for (std::size_t i = 0; i < makes.size(); ++i) {
        const auto* owners = program.makeTargetsOf(*makes[i]);
        if (!owners) {
            continue;
        }
        std::vector<TermPtr> names;
        for (const auto& owner : *owners) {
            names.push_back(Term::binary(owner));
        }
        targets.push_back(
            Term::tuple({Term::integer(static_cast<int64_t>(i)), Term::list(std::move(names))}));
    }
    // The list patterns that take a String apart, by their positions.
    const auto patterns = patternsOf(ast, order);
    std::vector<TermPtr> stringPatterns;
    for (std::size_t i = 0; i < patterns.size(); ++i) {
        if (program.destructuresString(*patterns[i])) {
            stringPatterns.push_back(Term::integer(static_cast<int64_t>(i)));
        }
    }
    // The parameters written as a bare type name, by their positions, with the
    // name of the `Type` record each matches.
    std::vector<TermPtr> typeSelectors;
    for (std::size_t i = 0; i < patterns.size(); ++i) {
        if (const auto name = program.typeSelectorOf(*patterns[i]); !name.empty()) {
            typeSelectors.push_back(
                Term::tuple({Term::integer(static_cast<int64_t>(i)), Term::binary(name)}));
        }
    }
    // The type patterns tested by their form alone, by their positions.
    std::vector<TermPtr> formOnly;
    for (std::size_t i = 0; i < patterns.size(); ++i) {
        if (program.testsFormOnly(*patterns[i])) {
            formOnly.push_back(Term::integer(static_cast<int64_t>(i)));
        }
    }
    // The patterns that name a constant, by their positions.
    std::vector<TermPtr> constants;
    for (std::size_t i = 0; i < patterns.size(); ++i) {
        if (program.matchesConstant(*patterns[i])) {
            constants.push_back(Term::integer(static_cast<int64_t>(i)));
        }
    }
    // The types whose constructors patterns match, by the patterns' positions.
    std::vector<TermPtr> constructors;
    for (std::size_t i = 0; i < patterns.size(); ++i) {
        if (const auto type = program.patternConstructorOf(*patterns[i]); !type.empty()) {
            constructors.push_back(
                Term::tuple({Term::integer(static_cast<int64_t>(i)), Term::binary(type)}));
        }
    }
    // The types of the named parameters and of the names patterns bind, by
    // their positions.
    const auto params = paramsOf(ast);
    std::vector<TermPtr> parameterTypes;
    for (std::size_t i = 0; i < params.size(); ++i) {
        if (const auto type = program.parameterTypeOf(*params[i])) {
            parameterTypes.push_back(
                Term::tuple(
                    {Term::integer(static_cast<int64_t>(i)), beam::encodeSemanticType(type)}));
        }
    }
    std::vector<TermPtr> boundTypes;
    for (std::size_t i = 0; i < patterns.size(); ++i) {
        if (const auto type = program.boundTypeOf(*patterns[i])) {
            boundTypes.push_back(
                Term::tuple(
                    {Term::integer(static_cast<int64_t>(i)), beam::encodeSemanticType(type)}));
        }
    }
    // What each function clause takes and returns, by its position: its result
    // first, `nil` for none.
    const auto clauses = clausesOf(ast);
    std::vector<TermPtr> clauseTypes;
    for (std::size_t i = 0; i < clauses.size(); ++i) {
        const auto* types = program.clauseTypesOf(*clauses[i]);
        if (!types) {
            continue;
        }
        std::vector<TermPtr> taken;
        for (const auto& param : types->params) {
            taken.push_back(beam::encodeSemanticType(param));
        }
        clauseTypes.push_back(
            Term::tuple(
                {Term::integer(static_cast<int64_t>(i)), beam::encodeSemanticType(types->result),
                 Term::list(std::move(taken))}));
    }
    // The overloads no value tells apart: a function by its position, each
    // overload's clauses by theirs in it.
    const auto functions = functionsOf(ast);
    std::vector<TermPtr> inseparable;
    for (std::size_t i = 0; i < functions.size(); ++i) {
        const auto* overloads = program.inseparableOverloadsOf(*functions[i]);
        if (!overloads) {
            continue;
        }
        std::vector<TermPtr> groups;
        for (const auto& overload : *overloads) {
            std::vector<TermPtr> positions;
            for (const auto* clause : overload) {
                positions.push_back(Term::integer(clause - functions[i]->clauses.data()));
            }
            groups.push_back(Term::list(std::move(positions)));
        }
        inseparable.push_back(
            Term::tuple({Term::integer(static_cast<int64_t>(i)), Term::list(std::move(groups))}));
    }
    std::unordered_map<const ast::FunctionDef*, int64_t> positionOf;
    for (std::size_t i = 0; i < functions.size(); ++i) {
        positionOf.emplace(functions[i], static_cast<int64_t>(i));
    }
    std::vector<TermPtr> rivals;
    for (std::size_t i = 0; i < functions.size(); ++i) {
        const auto* others = program.rivalsOf(*functions[i]);
        if (!others) {
            continue;
        }
        std::vector<TermPtr> positions;
        for (const auto* other : *others) {
            if (const auto at = positionOf.find(other); at != positionOf.end()) {
                positions.push_back(Term::integer(at->second));
            }
        }
        rivals.push_back(
            Term::tuple(
                {Term::integer(static_cast<int64_t>(i)), Term::list(std::move(positions))}));
    }
    const auto tested = testedTypesOf(params, patterns);
    std::vector<TermPtr> valueTests;
    for (std::size_t i = 0; i < tested.size(); ++i) {
        if (const auto test = program.valueTestOf(*tested[i])) {
            valueTests.push_back(
                Term::tuple({Term::integer(static_cast<int64_t>(i)), encodeValueTest(*test)}));
        }
    }
    std::vector<TermPtr> unions;
    const auto typeDefs = typeDefsOf(ast);
    for (std::size_t i = 0; i < typeDefs.size(); ++i) {
        if (typeDefs[i]->namesTypes) {
            unions.push_back(Term::integer(static_cast<int64_t>(i)));
        }
    }
    return beam::encodeEtf(
        Term::tuple({
            Term::atom("hir"),
            Term::integer(kMagic),
            Term::integer(kVersion),
            Term::integer(static_cast<int64_t>(order.size())),
            Term::list(std::move(entries)),
            Term::list(std::move(inherited)),
            Term::list(std::move(stringPatterns)),
            Term::list(std::move(targets)),
            Term::list(std::move(typeSelectors)),
            Term::list(std::move(formOnly)),
            Term::list(std::move(constants)),
            Term::list(std::move(constructors)),
            Term::list(std::move(parameterTypes)),
            Term::list(std::move(boundTypes)),
            Term::list(std::move(clauseTypes)),
            Term::list(std::move(inseparable)),
            Term::list(std::move(rivals)),
            Term::list(std::move(valueTests)),
            Term::list(std::move(unions)),
        }));
}

auto load(
    const ast::Program& ast,
    const std::vector<const ast::Expr*>& order,
    const std::vector<uint8_t>& bytes) -> std::unique_ptr<Program> {
    try {
        SaxReader sax(bytes.data(), bytes.size());
        if (sax.beginTuple() != kParts || sax.readAtom() != "hir" || sax.readInt() != kMagic ||
            sax.readInt() != kVersion || sax.readInt() != static_cast<int64_t>(order.size())) {
            return nullptr;
        }
        std::unordered_map<const ast::Expr*, Target> targets;
        auto answers = std::make_unique<Answers>();
        const auto count = sax.beginList();
        for (size_t entry = 0; entry < count; ++entry) {
            const auto fields = sax.beginTuple();
            const auto index = static_cast<std::size_t>(sax.readInt());
            if (index >= order.size()) {
                return nullptr;
            }
            const auto* expr = order[index];
            if (sax.nextIsAtom()) {
                sax.readAtom();
            } else {
                targets.emplace(expr, targetFromSax(sax));
            }
            if (auto type = beam::decodeSemanticType(sax)) {
                answers->types.emplace(expr, type);
            }
            if (sax.nextIsAtom()) {
                sax.readAtom();
            } else {
                sax.beginTuple();
                semantic::StaticTypeAnswer answer;
                answer.type = structuredFromSax(sax);
                answer.evaluateArgument = sax.readBool();
                if (const auto* call = dotCallOf(*expr)) {
                    answers->typeOfAnswers.emplace(call, std::move(answer));
                }
            }
            if (sax.nextIsAtom()) {
                sax.readAtom();
            } else {
                answers->selected.emplace(expr, beam::decodeSignature(sax));
            }
            // Distinct arguments shown through their own type: an entry
            // written before this field existed has five elements.
            if (fields > 5) {
                const auto shown = sax.beginList();
                for (size_t i = 0; i < shown; ++i) {
                    sax.beginTuple();
                    const auto position = static_cast<std::size_t>(sax.readInt());
                    answers->shownThroughDistinct[expr].emplace_back(position, sax.readBinary());
                }
                sax.endList();
            }
        }
        sax.endList();
        const auto makes = makesOf(ast);
        const auto blocks = sax.beginList();
        for (size_t block = 0; block < blocks; ++block) {
            sax.beginTuple();
            const auto index = static_cast<std::size_t>(sax.readInt());
            if (index >= makes.size()) {
                return nullptr;
            }
            auto& defaults = answers->inheritedDefaults[makes[index]];
            const auto count = sax.beginList();
            for (size_t i = 0; i < count; ++i) {
                sax.beginTuple();
                auto trait = sax.readBinary();
                defaults.push_back({std::move(trait), sax.readBinary()});
            }
            sax.endList();
        }
        sax.endList();
        const auto patterns = patternsOf(ast, order);
        const auto strings = sax.beginList();
        for (size_t i = 0; i < strings; ++i) {
            const auto index = static_cast<std::size_t>(sax.readInt());
            if (index >= patterns.size()) {
                return nullptr;
            }
            answers->stringPatterns.insert(patterns[index]);
        }
        sax.endList();
        const auto targetBlocks = sax.beginList();
        for (size_t block = 0; block < targetBlocks; ++block) {
            sax.beginTuple();
            const auto index = static_cast<std::size_t>(sax.readInt());
            if (index >= makes.size()) {
                return nullptr;
            }
            auto& owners = answers->makeTargets[makes[index]];
            const auto count = sax.beginList();
            for (size_t i = 0; i < count; ++i) {
                owners.push_back(sax.readBinary());
            }
            sax.endList();
        }
        sax.endList();
        const auto selectors = sax.beginList();
        for (size_t i = 0; i < selectors; ++i) {
            sax.beginTuple();
            const auto index = static_cast<std::size_t>(sax.readInt());
            if (index >= patterns.size()) {
                return nullptr;
            }
            answers->typeSelectors.emplace(patterns[index], sax.readBinary());
        }
        sax.endList();
        const auto formOnly = sax.beginList();
        for (size_t i = 0; i < formOnly; ++i) {
            const auto index = static_cast<std::size_t>(sax.readInt());
            if (index >= patterns.size()) {
                return nullptr;
            }
            answers->formOnlyTypePatterns.insert(patterns[index]);
        }
        sax.endList();
        const auto constants = sax.beginList();
        for (size_t i = 0; i < constants; ++i) {
            const auto index = static_cast<std::size_t>(sax.readInt());
            if (index >= patterns.size()) {
                return nullptr;
            }
            answers->constantPatterns.insert(patterns[index]);
        }
        sax.endList();
        const auto constructors = sax.beginList();
        for (size_t i = 0; i < constructors; ++i) {
            sax.beginTuple();
            const auto index = static_cast<std::size_t>(sax.readInt());
            if (index >= patterns.size()) {
                return nullptr;
            }
            answers->patternConstructors.emplace(patterns[index], sax.readBinary());
        }
        sax.endList();
        const auto params = paramsOf(ast);
        const auto parameterTypes = sax.beginList();
        for (size_t i = 0; i < parameterTypes; ++i) {
            sax.beginTuple();
            const auto index = static_cast<std::size_t>(sax.readInt());
            if (index >= params.size()) {
                return nullptr;
            }
            if (auto type = beam::decodeSemanticType(sax)) {
                answers->parameterTypes.emplace(params[index], std::move(type));
            }
        }
        sax.endList();
        const auto boundTypes = sax.beginList();
        for (size_t i = 0; i < boundTypes; ++i) {
            sax.beginTuple();
            const auto index = static_cast<std::size_t>(sax.readInt());
            if (index >= patterns.size()) {
                return nullptr;
            }
            if (auto type = beam::decodeSemanticType(sax)) {
                answers->boundPatternTypes.emplace(patterns[index], std::move(type));
            }
        }
        sax.endList();
        const auto clauses = clausesOf(ast);
        const auto clauseTypes = sax.beginList();
        for (size_t i = 0; i < clauseTypes; ++i) {
            sax.beginTuple();
            const auto index = static_cast<std::size_t>(sax.readInt());
            if (index >= clauses.size()) {
                return nullptr;
            }
            semantic::ClauseTypes types;
            types.result = beam::decodeSemanticType(sax);
            const auto taken = sax.beginList();
            for (size_t k = 0; k < taken; ++k) {
                types.params.push_back(beam::decodeSemanticType(sax));
            }
            sax.endList();
            answers->clauseTypes.emplace(clauses[index], std::move(types));
        }
        sax.endList();
        const auto functions = functionsOf(ast);
        const auto inseparable = sax.beginList();
        for (size_t i = 0; i < inseparable; ++i) {
            sax.beginTuple();
            const auto index = static_cast<std::size_t>(sax.readInt());
            if (index >= functions.size()) {
                return nullptr;
            }
            const auto& written = functions[index]->clauses;
            auto& overloads = answers->inseparableOverloads[functions[index]];
            const auto groups = sax.beginList();
            for (size_t group = 0; group < groups; ++group) {
                auto& overload = overloads.emplace_back();
                const auto positions = sax.beginList();
                for (size_t k = 0; k < positions; ++k) {
                    const auto position = static_cast<std::size_t>(sax.readInt());
                    if (position >= written.size()) {
                        return nullptr;
                    }
                    overload.push_back(&written[position]);
                }
                sax.endList();
            }
            sax.endList();
        }
        sax.endList();
        const auto rivals = sax.beginList();
        for (size_t i = 0; i < rivals; ++i) {
            sax.beginTuple();
            const auto index = static_cast<std::size_t>(sax.readInt());
            if (index >= functions.size()) {
                return nullptr;
            }
            auto& others = answers->rivalFunctions[functions[index]];
            const auto positions = sax.beginList();
            for (size_t k = 0; k < positions; ++k) {
                const auto position = static_cast<std::size_t>(sax.readInt());
                if (position >= functions.size()) {
                    return nullptr;
                }
                others.push_back(functions[position]);
            }
            sax.endList();
        }
        sax.endList();
        const auto tested = testedTypesOf(paramsOf(ast), patterns);
        const auto valueTests = sax.beginList();
        for (size_t i = 0; i < valueTests; ++i) {
            sax.beginTuple();
            const auto index = static_cast<std::size_t>(sax.readInt());
            if (index >= tested.size()) {
                return nullptr;
            }
            answers->valueTests.emplace(tested[index], decodeValueTest(sax));
        }
        sax.endList();
        const auto typeDefs = typeDefsOf(ast);
        const auto unions = sax.beginList();
        for (size_t i = 0; i < unions; ++i) {
            const auto index = static_cast<std::size_t>(sax.readInt());
            if (index >= typeDefs.size()) {
                return nullptr;
            }
            typeDefs[index]->namesTypes = true;
        }
        sax.endList();
        return std::make_unique<Program>(ast, targets, std::move(answers));
    } catch (const std::exception&) {
        return nullptr;
    }
}

} // namespace kex::hir
