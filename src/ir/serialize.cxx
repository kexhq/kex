#include "serialize.hxx"

#include "../beam/etf.hxx"

#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>

namespace kex::ir {

namespace {

using beam::Term;
using beam::TermPtr;

// Bumped whenever a node's shape below changes, or what a call names.
constexpr int64_t kFormat = 9;

auto str(const std::string& s) -> TermPtr {
    return Term::binary(s);
}
auto boolean(bool b) -> TermPtr {
    return Term::boolean(b);
}
auto integer(int64_t i) -> TermPtr {
    return Term::integer(i);
}
auto absent() -> TermPtr {
    return Term::atom("nil");
}

auto encodeExpr(const ExprPtr& e) -> TermPtr;
auto encodePattern(const PatternPtr& p) -> TermPtr;

auto exprs(const std::vector<ExprPtr>& es) -> TermPtr {
    std::vector<TermPtr> out;
    for (const auto& e : es) {
        out.push_back(encodeExpr(e));
    }
    return Term::list(std::move(out));
}
auto patterns(const std::vector<PatternPtr>& ps) -> TermPtr {
    std::vector<TermPtr> out;
    for (const auto& p : ps) {
        out.push_back(encodePattern(p));
    }
    return Term::list(std::move(out));
}
auto strings(const std::vector<std::string>& ss) -> TermPtr {
    std::vector<TermPtr> out;
    for (const auto& s : ss) {
        out.push_back(str(s));
    }
    return Term::list(std::move(out));
}
auto optionalExpr(const std::optional<ExprPtr>& e) -> TermPtr {
    return e && *e ? encodeExpr(*e) : absent();
}
auto clauses(const std::vector<MatchClause>& cs) -> TermPtr {
    std::vector<TermPtr> out;
    for (const auto& c : cs) {
        out.push_back(
            Term::tuple({patterns(c.patterns), optionalExpr(c.guard), encodeExpr(c.body)}));
    }
    return Term::list(std::move(out));
}

// `nil` for the many that are Any.
auto encodeType(const Type& type) -> TermPtr {
    return type.known()
               ? Term::tuple({integer(static_cast<int64_t>(type.kind)), str(type.name.text())})
               : absent();
}

auto encodeProven(const Proven& p) -> TermPtr {
    return Term::tuple(
        {integer(static_cast<int64_t>(p.kind)), str(p.record), integer(p.recordSize),
         encodeType(p.type)});
}

auto encodePattern(const PatternPtr& p) -> TermPtr {
    if (!p) {
        return absent();
    }
    return Term::tuple(
        {integer(static_cast<int64_t>(p->kind)), integer(static_cast<int64_t>(p->litKind)),
         str(p->litText), boolean(p->litBool), str(p->name), str(p->tag), patterns(p->args),
         encodePattern(p->rest), boolean(p->ofString), str(p->alias), encodeProven(p->proven)});
}

auto encodeExpr(const ExprPtr& e) -> TermPtr {
    if (!e) {
        return absent();
    }
    return std::visit(
        [](const auto& n) -> TermPtr {
            using T = std::decay_t<decltype(n)>;
            if constexpr (std::is_same_v<T, Lit>) {
                return Term::tuple(
                    {Term::atom("lit"), integer(static_cast<int64_t>(n.kind)), str(n.text),
                     boolean(n.boolValue)});
            } else if constexpr (std::is_same_v<T, Var>) {
                return Term::tuple({Term::atom("var"), str(n.name)});
            } else if constexpr (std::is_same_v<T, Intrinsic>) {
                return Term::tuple(
                    {Term::atom("op"), integer(static_cast<int64_t>(n.op)), exprs(n.args),
                     str(n.overflowSite), integer(static_cast<int64_t>(n.operands)), boolean(n.raw),
                     str(n.faultSite)});
            } else if constexpr (std::is_same_v<T, Call>) {
                return Term::tuple(
                    {Term::atom("call"), str(n.module), str(n.name), integer(n.arity),
                     exprs(n.args), boolean(n.tail), str(n.faultSite), encodeProven(n.receiver)});
            } else if constexpr (std::is_same_v<T, CallIndirect>) {
                return Term::tuple(
                    {Term::atom("apply"), encodeExpr(n.callee), exprs(n.args), boolean(n.tail),
                     str(n.faultSite)});
            } else if constexpr (std::is_same_v<T, Let>) {
                return Term::tuple(
                    {Term::atom("let"), str(n.name), encodeExpr(n.value), encodeExpr(n.body),
                     encodeProven(n.proven)});
            } else if constexpr (std::is_same_v<T, Seq>) {
                return Term::tuple({Term::atom("seq"), exprs(n.exprs)});
            } else if constexpr (std::is_same_v<T, Match>) {
                return Term::tuple(
                    {Term::atom("match"), exprs(n.subjects), clauses(n.clauses),
                     integer(static_cast<int64_t>(n.guards)), str(n.unmatchedAt)});
            } else if constexpr (std::is_same_v<T, Construct>) {
                return Term::tuple({Term::atom("construct"), str(n.tag), exprs(n.args)});
            } else if constexpr (std::is_same_v<T, MakeTuple>) {
                return Term::tuple({Term::atom("tuple"), exprs(n.elements)});
            } else if constexpr (std::is_same_v<T, MakeList>) {
                return Term::tuple({Term::atom("list"), exprs(n.elements), optionalExpr(n.rest)});
            } else if constexpr (std::is_same_v<T, FieldGet>) {
                return Term::tuple(
                    {Term::atom("field"), encodeExpr(n.record), integer(n.position),
                     str(n.fieldName), encodeType(n.type)});
            } else if constexpr (std::is_same_v<T, Convert>) {
                return Term::tuple(
                    {Term::atom("convert"), encodeExpr(n.value), encodeType(n.from),
                     encodeType(n.to)});
            } else if constexpr (std::is_same_v<T, Lambda>) {
                std::vector<TermPtr> proven;
                for (const auto& p : n.proven) {
                    proven.push_back(encodeProven(p));
                }
                return Term::tuple(
                    {Term::atom("lambda"), strings(n.params), encodeExpr(n.body),
                     boolean(n.ownReturnScope), boolean(n.pure), Term::list(std::move(proven))});
            } else if constexpr (std::is_same_v<T, Return>) {
                return Term::tuple({Term::atom("return"), encodeExpr(n.value)});
            } else if constexpr (std::is_same_v<T, TryThrow>) {
                return Term::tuple({Term::atom("throw"), encodeExpr(n.error)});
            } else if constexpr (std::is_same_v<T, TryCatch>) {
                return Term::tuple(
                    {Term::atom(n.tryOnly ? "try_failure" : "try"), encodeExpr(n.body),
                     clauses(n.clauses)});
            } else if constexpr (std::is_same_v<T, LetRec>) {
                return Term::tuple(
                    {Term::atom("letrec"), str(n.name), strings(n.params), encodeExpr(n.funBody),
                     encodeExpr(n.contBody)});
            } else {
                static_assert(std::is_same_v<T, Receive>);
                std::vector<TermPtr> arms;
                for (const auto& c : n.clauses) {
                    arms.push_back(
                        Term::tuple(
                            {encodePattern(c.pattern), encodeExpr(c.body), optionalExpr(c.guard)}));
                }
                return Term::tuple(
                    {Term::atom("receive"), Term::list(std::move(arms)),
                     n.senderVar ? str(*n.senderVar) : absent(), optionalExpr(n.timeout),
                     optionalExpr(n.afterBody)});
            }
        },
        e->node);
}

auto encodeFunction(const FunDef& f) -> TermPtr {
    std::vector<TermPtr> cs;
    for (const auto& c : f.clauses) {
        cs.push_back(
            Term::tuple(
                {patterns(c.params), optionalExpr(c.guard), encodeExpr(c.body), strings(c.routes),
                 optionalExpr(c.test), encodeType(c.result)}));
    }
    return Term::tuple(
        {str(f.name), integer(f.arity), Term::list(std::move(cs)), boolean(f.exported),
         strings(f.dictionaryTraits), boolean(f.hasCapabilityContext), boolean(f.isFreeFunction),
         str(f.declaringModule), boolean(f.isCollisionDispatcher), boolean(f.isFieldAccessor)});
}

// ---- decoding ----

auto isAbsent(const TermPtr& t) -> bool {
    return t->isAtom("nil");
}
auto text(const TermPtr& t) -> std::string {
    return t->asBinaryStr();
}
auto flag(const TermPtr& t) -> bool {
    if (t->isAtom("true")) {
        return true;
    }
    if (t->isAtom("false")) {
        return false;
    }
    throw std::runtime_error("IR: expected a boolean");
}
auto at(const std::vector<TermPtr>& elements, std::size_t i) -> const TermPtr& {
    if (i >= elements.size()) {
        throw std::runtime_error("IR: node too short");
    }
    return elements[i];
}

auto decodeExpr(const TermPtr& t) -> ExprPtr;
auto decodePattern(const TermPtr& t) -> PatternPtr;

auto decodeExprs(const TermPtr& t) -> std::vector<ExprPtr> {
    std::vector<ExprPtr> out;
    for (const auto& e : t->asList()) {
        out.push_back(decodeExpr(e));
    }
    return out;
}
auto decodePatterns(const TermPtr& t) -> std::vector<PatternPtr> {
    std::vector<PatternPtr> out;
    for (const auto& p : t->asList()) {
        out.push_back(decodePattern(p));
    }
    return out;
}
auto decodeStrings(const TermPtr& t) -> std::vector<std::string> {
    std::vector<std::string> out;
    for (const auto& s : t->asList()) {
        out.push_back(text(s));
    }
    return out;
}
auto decodeOptional(const TermPtr& t) -> std::optional<ExprPtr> {
    if (isAbsent(t)) {
        return std::nullopt;
    }
    return decodeExpr(t);
}
auto decodeClauses(const TermPtr& t) -> std::vector<MatchClause> {
    std::vector<MatchClause> out;
    for (const auto& c : t->asList()) {
        const auto& f = c->asTuple();
        MatchClause clause;
        clause.patterns = decodePatterns(at(f, 0));
        clause.guard = decodeOptional(at(f, 1));
        clause.body = decodeExpr(at(f, 2));
        out.push_back(std::move(clause));
    }
    return out;
}

auto decodeType(const TermPtr& t) -> Type {
    if (isAbsent(t)) {
        return {};
    }
    const auto& f = t->asTuple();
    return Type{static_cast<Type::Kind>(at(f, 0)->asInt()), text(at(f, 1))};
}

auto decodeProven(const TermPtr& t) -> Proven {
    const auto& f = t->asTuple();
    return Proven{
        static_cast<ValueKind>(at(f, 0)->asInt()), text(at(f, 1)),
        static_cast<int>(at(f, 2)->asInt()), decodeType(at(f, 3))};
}

auto decodePattern(const TermPtr& t) -> PatternPtr {
    beam::ensureStackForDecoding();
    if (isAbsent(t)) {
        return nullptr;
    }
    const auto& f = t->asTuple();
    auto p = std::make_unique<Pattern>();
    p->kind = static_cast<PatKind>(at(f, 0)->asInt());
    p->litKind = static_cast<LitKind>(at(f, 1)->asInt());
    p->litText = text(at(f, 2));
    p->litBool = flag(at(f, 3));
    p->name = text(at(f, 4));
    p->tag = text(at(f, 5));
    p->args = decodePatterns(at(f, 6));
    p->rest = decodePattern(at(f, 7));
    p->ofString = flag(at(f, 8));
    p->alias = text(at(f, 9));
    p->proven = decodeProven(at(f, 10));
    return p;
}

auto decodeExpr(const TermPtr& t) -> ExprPtr {
    beam::ensureStackForDecoding();
    if (isAbsent(t)) {
        return nullptr;
    }
    const auto& f = t->asTuple();
    const auto& kind = at(f, 0)->asAtom();
    auto e = std::make_unique<Expr>();
    if (kind == "lit") {
        e->node = Lit{static_cast<LitKind>(at(f, 1)->asInt()), text(at(f, 2)), flag(at(f, 3))};
    } else if (kind == "var") {
        e->node = Var{text(at(f, 1))};
    } else if (kind == "op") {
        e->node = Intrinsic{
            static_cast<Op>(at(f, 1)->asInt()),       decodeExprs(at(f, 2)), text(at(f, 3)),
            static_cast<Operands>(at(f, 4)->asInt()), flag(at(f, 5)),        text(at(f, 6))};
    } else if (kind == "call") {
        e->node = Call{text(at(f, 1)),        text(at(f, 2)), static_cast<int>(at(f, 3)->asInt()),
                       decodeExprs(at(f, 4)), flag(at(f, 5)), text(at(f, 6)),
                       decodeProven(at(f, 7))};
    } else if (kind == "apply") {
        e->node = CallIndirect{
            decodeExpr(at(f, 1)), decodeExprs(at(f, 2)), flag(at(f, 3)), text(at(f, 4))};
    } else if (kind == "let") {
        e->node =
            Let{text(at(f, 1)), decodeExpr(at(f, 2)), decodeExpr(at(f, 3)), decodeProven(at(f, 4))};
    } else if (kind == "seq") {
        e->node = Seq{decodeExprs(at(f, 1))};
    } else if (kind == "match") {
        Match m;
        m.subjects = decodeExprs(at(f, 1));
        m.clauses = decodeClauses(at(f, 2));
        m.guards = static_cast<GuardExpansion>(at(f, 3)->asInt());
        m.unmatchedAt = text(at(f, 4));
        e->node = std::move(m);
    } else if (kind == "construct") {
        e->node = Construct{text(at(f, 1)), decodeExprs(at(f, 2))};
    } else if (kind == "tuple") {
        e->node = MakeTuple{decodeExprs(at(f, 1))};
    } else if (kind == "list") {
        e->node = MakeList{decodeExprs(at(f, 1)), decodeOptional(at(f, 2))};
    } else if (kind == "field") {
        e->node = FieldGet{
            decodeExpr(at(f, 1)), static_cast<int>(at(f, 2)->asInt()), text(at(f, 3)),
            decodeType(at(f, 4))};
    } else if (kind == "convert") {
        e->node = Convert{decodeExpr(at(f, 1)), decodeType(at(f, 2)), decodeType(at(f, 3))};
    } else if (kind == "lambda") {
        std::vector<Proven> proven;
        for (const auto& p : at(f, 5)->asList()) {
            proven.push_back(decodeProven(p));
        }
        e->node = Lambda{
            decodeStrings(at(f, 1)), decodeExpr(at(f, 2)), flag(at(f, 3)), flag(at(f, 4)),
            std::move(proven)};
    } else if (kind == "return") {
        e->node = Return{decodeExpr(at(f, 1))};
    } else if (kind == "throw") {
        e->node = TryThrow{decodeExpr(at(f, 1))};
    } else if (kind == "try" || kind == "try_failure") {
        e->node = TryCatch{decodeExpr(at(f, 1)), decodeClauses(at(f, 2)), kind == "try_failure"};
    } else if (kind == "letrec") {
        e->node = LetRec{
            text(at(f, 1)), decodeStrings(at(f, 2)), decodeExpr(at(f, 3)), decodeExpr(at(f, 4))};
    } else if (kind == "receive") {
        Receive r;
        for (const auto& arm : at(f, 1)->asList()) {
            const auto& a = arm->asTuple();
            r.clauses.push_back(
                ReceiveClause{
                    decodePattern(at(a, 0)), decodeExpr(at(a, 1)),
                    a.size() > 2 ? decodeOptional(at(a, 2)) : std::nullopt});
        }
        if (!isAbsent(at(f, 2))) {
            r.senderVar = text(at(f, 2));
        }
        r.timeout = decodeOptional(at(f, 3));
        r.afterBody = decodeOptional(at(f, 4));
        e->node = std::move(r);
    } else {
        throw std::runtime_error("IR: unknown node '" + kind + "'");
    }
    return e;
}

auto decodeFunction(const TermPtr& t) -> FunDef {
    const auto& f = t->asTuple();
    FunDef fn;
    fn.name = text(at(f, 0));
    fn.arity = static_cast<int>(at(f, 1)->asInt());
    for (const auto& c : at(f, 2)->asList()) {
        const auto& cf = c->asTuple();
        FunClause clause;
        clause.params = decodePatterns(at(cf, 0));
        clause.guard = decodeOptional(at(cf, 1));
        clause.body = decodeExpr(at(cf, 2));
        clause.routes = decodeStrings(at(cf, 3));
        clause.test = decodeOptional(at(cf, 4));
        clause.result = decodeType(at(cf, 5));
        fn.clauses.push_back(std::move(clause));
    }
    fn.exported = flag(at(f, 3));
    fn.dictionaryTraits = decodeStrings(at(f, 4));
    fn.hasCapabilityContext = flag(at(f, 5));
    fn.isFreeFunction = flag(at(f, 6));
    fn.declaringModule = text(at(f, 7));
    fn.isCollisionDispatcher = flag(at(f, 8));
    fn.isFieldAccessor = flag(at(f, 9));
    return fn;
}

} // namespace

// {kex_ir_table, Format, [{Name, Arity, <<function as ETF>>}]}
auto encodeFunctionTable(const std::vector<FunDef>& functions) -> std::vector<uint8_t> {
    std::vector<TermPtr> out;
    for (const auto& f : functions) {
        out.push_back(
            Term::tuple(
                {str(f.name), integer(f.arity), Term::binary(beam::encodeEtf(encodeFunction(f)))}));
    }
    return beam::encodeEtf(
        Term::tuple({Term::atom("kex_ir_table"), integer(kFormat), Term::list(std::move(out))}));
}

namespace {

auto encodeDeclared(const semantic::StructuredType& type) -> TermPtr {
    std::vector<TermPtr> args;
    for (const auto& arg : type.args) {
        args.push_back(encodeDeclared(arg));
    }
    return Term::tuple({str(type.name), Term::list(std::move(args)), integer(type.pure)});
}

auto decodeDeclared(const TermPtr& term) -> semantic::StructuredType {
    const auto& t = term->asTuple();
    semantic::StructuredType type;
    type.name = text(at(t, 0));
    for (const auto& arg : at(t, 1)->asList()) {
        type.args.push_back(decodeDeclared(arg));
    }
    type.pure = at(t, 2)->asInt() != 0;
    return type;
}

auto encodeShape(const ValueShape& shape) -> TermPtr {
    auto fields = absent();
    if (shape.fields) {
        fields = strings(*shape.fields);
    }
    std::vector<TermPtr> functions;
    for (const auto& [name, function] : shape.functions) {
        functions.push_back(
            Term::tuple({str(name), str(function.name), strings(function.modules)}));
    }
    std::vector<TermPtr> types;
    for (const auto& type : shape.types) {
        types.push_back(encodeDeclared(type));
    }
    std::vector<TermPtr> defaulted;
    for (const bool has : shape.defaulted) {
        defaulted.push_back(integer(has));
    }
    return Term::tuple(
        {str(shape.tag), integer(shape.arity), str(shape.type), str(shape.shown), str(shape.owner),
         fields, Term::list(std::move(functions)), Term::list(std::move(types)),
         Term::list(std::move(defaulted)), str(shape.defaultsModule)});
}

auto decodeShape(const TermPtr& term) -> ValueShape {
    const auto& s = term->asTuple();
    ValueShape shape;
    shape.tag = text(at(s, 0));
    shape.arity = static_cast<int>(at(s, 1)->asInt());
    shape.type = text(at(s, 2));
    shape.shown = text(at(s, 3));
    shape.owner = text(at(s, 4));
    if (!isAbsent(at(s, 5))) {
        shape.fields = decodeStrings(at(s, 5));
    }
    for (const auto& entry : at(s, 6)->asList()) {
        const auto& f = entry->asTuple();
        shape.functions.emplace(
            text(at(f, 0)), ValueShape::Function{text(at(f, 1)), decodeStrings(at(f, 2))});
    }
    for (const auto& type : at(s, 7)->asList()) {
        shape.types.push_back(decodeDeclared(type));
    }
    for (const auto& has : at(s, 8)->asList()) {
        shape.defaulted.push_back(has->asInt() != 0);
    }
    shape.defaultsModule = text(at(s, 9));
    return shape;
}

} // namespace

auto encodeLibrary(const LibraryIr& library) -> std::vector<uint8_t> {
    std::vector<TermPtr> tables;
    for (const auto& [module, table] : library.tables) {
        tables.push_back(Term::tuple({str(module), Term::binary(table)}));
    }
    std::vector<TermPtr> shapes;
    for (const auto& shape : library.shapes) {
        shapes.push_back(encodeShape(shape));
    }
    return beam::encodeEtf(
        Term::tuple({Term::list(std::move(tables)), Term::list(std::move(shapes))}));
}

auto decodeLibrary(const std::vector<uint8_t>& bytes) -> LibraryIr {
    LibraryIr library;
    const auto term = beam::decodeEtf(bytes);
    const auto& top = term->asTuple();
    for (const auto& entry : at(top, 0)->asList()) {
        const auto& e = entry->asTuple();
        library.tables.emplace(text(at(e, 0)), at(e, 1)->asBinary());
    }
    for (const auto& shape : at(top, 1)->asList()) {
        library.shapes.push_back(decodeShape(shape));
    }
    return library;
}

FunctionTable::FunctionTable(const std::vector<uint8_t>& bytes) {
    const auto term = beam::decodeEtf(bytes);
    const auto& top = term->asTuple();
    if (!at(top, 0)->isAtom("kex_ir_table") || at(top, 1)->asInt() != kFormat) {
        throw std::runtime_error("IR: another format");
    }
    for (const auto& entry : at(top, 2)->asList()) {
        const auto& e = entry->asTuple();
        m_encoded.emplace(
            Key{text(at(e, 0)), static_cast<int>(at(e, 1)->asInt())}, at(e, 2)->asBinary());
    }
}

FunctionTable::FunctionTable(std::vector<FunDef> functions) {
    for (auto& fn : functions) {
        Key key{fn.name, fn.arity};
        m_decoded.emplace(std::move(key), std::move(fn));
    }
}

auto FunctionTable::find(const std::string& name, int arity) -> const FunDef* {
    const Key key{name, arity};
    if (const auto done = m_decoded.find(key); done != m_decoded.end()) {
        return &done->second;
    }
    const auto encoded = m_encoded.find(key);
    if (encoded == m_encoded.end()) {
        return nullptr;
    }
    auto fn = decodeFunction(beam::decodeEtf(encoded->second));
    m_encoded.erase(encoded);
    return &m_decoded.emplace(key, std::move(fn)).first->second;
}

auto ForeignFunctionSource::set(ForeignFunctions load) -> void {
    const std::lock_guard lock(m_mutex);
    m_load = std::move(load);
    m_tables.clear();
}

auto ForeignFunctionSource::find(const std::string& module, const std::string& name, int arity)
    -> const FunDef* {
    const std::lock_guard lock(m_mutex);
    if (!m_load) {
        return nullptr;
    }
    auto table = m_tables.find(module);
    if (table == m_tables.end()) {
        std::optional<FunctionTable> loaded;
        try {
            loaded = m_load(module);
        } catch (const std::exception&) {
            loaded.reset();
        }
        table = m_tables.emplace(module, std::move(loaded)).first;
    }
    if (!table->second) {
        return nullptr;
    }
    // A table that holds a function but cannot decode it is as good as one
    // without it.
    try {
        return table->second->find(name, arity);
    } catch (const std::exception&) {
        return nullptr;
    }
}

} // namespace kex::ir
