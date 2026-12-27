#include "reify.hxx"

#include "../ast/clone.hxx"
#include "../semantic/typechecker.hxx"

#include <algorithm>
#include <variant>

namespace kex::compiled {

using interpreter::ValuePtr;

namespace {

auto make(const SourceLocation& location) -> ast::ExprPtr {
    auto expr = std::make_unique<ast::Expr>();
    expr->location = location;
    return expr;
}

// The length of the one retag code `codes` starts with (RecordRetags).
auto codeLength(std::string_view codes) -> std::size_t {
    if (codes.empty()) {
        return 0;
    }
    switch (codes.front()) {
        case 'D': {
            const auto end = codes.find(';');
            return end == std::string_view::npos ? codes.size() : end + 1;
        }
        case 'L':
        case 'O': return 1 + codeLength(codes.substr(1));
        case 'M': {
            const auto key = codeLength(codes.substr(1));
            return 1 + key + codeLength(codes.substr(1 + key));
        }
        case 'T': {
            const auto end = codes.find(';');
            if (end == std::string_view::npos) {
                return codes.size();
            }
            const auto count = std::stoul(std::string(codes.substr(1, end - 1)));
            auto length = end + 1;
            for (std::size_t i = 0; i < count; i++) {
                length += codeLength(codes.substr(length));
            }
            return length;
        }
        default: return 1;
    }
}

// The code `codes` starts with, "" for `_`.
auto firstCode(std::string_view codes) -> std::string_view {
    const auto code = codes.substr(0, codeLength(codes));
    return code == "_" ? std::string_view{} : code;
}

// The codes of each part of a tuple or map code, in order.
auto partCodes(std::string_view code) -> std::vector<std::string_view> {
    std::vector<std::string_view> parts;
    auto rest = code.substr(code.front() == 'T' ? code.find(';') + 1 : 1);
    while (!rest.empty()) {
        parts.push_back(firstCode(rest));
        rest.remove_prefix(codeLength(rest));
    }
    return parts;
}

auto partCode(const std::vector<std::string_view>& parts, std::size_t i) -> std::string_view {
    return i < parts.size() ? parts[i] : std::string_view{};
}

// `literal.as(Identity)`, written as the parser reads `.as(Ids.User.UserId)`:
// the type spelled out by its identity, which reaches it from any module.
auto retagged(ast::ExprPtr literal, std::string_view identity, const SourceLocation& location)
    -> ast::ExprPtr {
    auto type = std::make_unique<ast::TypeExpr>();
    type->location = location;
    type->namesType = true;
    ast::TypeName name;
    std::size_t start = 0;
    for (;;) {
        const auto dot = identity.find('.', start);
        name.parts.emplace_back(identity.substr(
            start, dot == std::string_view::npos ? std::string_view::npos : dot - start));
        if (dot == std::string_view::npos) {
            break;
        }
        start = dot + 1;
    }
    auto head = make(location);
    head->kind = ast::UpperIdentifier{name.parts.back()};
    type->kind = std::move(name);
    ast::MethodCall call;
    call.receiver = std::move(literal);
    call.method = "as";
    call.args.push_back(std::move(head));
    call.targetType = std::move(type);
    call.parenthesized = true;
    auto out = make(location);
    out->kind = std::move(call);
    return out;
}

} // namespace

auto retagCode(const semantic::TypePtr& type, const semantic::TypeChecker& checker) -> std::string {
    if (!type) {
        return {};
    }
    if (auto identity = checker.distinctIdentity(type); !identity.empty()) {
        return "D" + identity + ";";
    }
    const auto part = [&](const semantic::TypePtr& inner) {
        auto code = retagCode(inner, checker);
        return code.empty() ? std::string("_") : code;
    };
    if (const auto* list = std::get_if<semantic::ListType>(&type->kind)) {
        auto inner = retagCode(list->element, checker);
        return inner.empty() ? inner : "L" + inner;
    }
    if (const auto* optional = std::get_if<semantic::OptionalType>(&type->kind)) {
        auto inner = retagCode(optional->inner, checker);
        return inner.empty() ? inner : "O" + inner;
    }
    if (const auto* map = std::get_if<semantic::MapType>(&type->kind)) {
        if (retagCode(map->key, checker).empty() && retagCode(map->value, checker).empty()) {
            return {};
        }
        return "M" + part(map->key) + part(map->value);
    }
    if (const auto* tuple = std::get_if<semantic::TupleType>(&type->kind)) {
        std::string parts;
        bool any = false;
        for (const auto& element : tuple->elements) {
            const auto code = retagCode(element, checker);
            any = any || !code.empty();
            parts += code.empty() ? "_" : code;
        }
        return any ? "T" + std::to_string(tuple->elements.size()) + ";" + parts : std::string{};
    }
    return {};
}

auto recordRetags(const semantic::TypeChecker& checker) -> RecordRetags {
    RecordRetags retags;
    checker.forEachRecordField(
        [&](const std::string& record, const std::string& field, const semantic::TypePtr& type) {
            if (auto code = retagCode(type, checker); !code.empty()) {
                retags[record][field] = std::move(code);
            }
        });
    return retags;
}

auto valueToLiteral(
    const ValuePtr& value,
    const SourceLocation& location,
    ReifyFailure& failure,
    const ReifyContext& context,
    std::string_view retag) -> ast::ExprPtr {
    if (!value) {
        failure = {diag::Code::ConstantNotInlinableNoValue, {}};
        return nullptr;
    }
    // A placeholder is the expression it stands for, typed as written.
    if (!retag.empty() && retag.front() == 'D' &&
        !std::holds_alternative<interpreter::PlaceholderValue>(value->data)) {
        auto backing = valueToLiteral(value, location, failure, context);
        if (!backing) {
            return nullptr;
        }
        if (context.retagsWritten) {
            ++*context.retagsWritten;
        }
        return retagged(std::move(backing), retag.substr(1, codeLength(retag) - 2), location);
    }
    const auto inner = !retag.empty() && (retag.front() == 'L' || retag.front() == 'O')
                           ? firstCode(retag.substr(1))
                           : std::string_view{};
    const auto parts = !retag.empty() && (retag.front() == 'T' || retag.front() == 'M')
                           ? partCodes(retag)
                           : std::vector<std::string_view>{};
    return std::visit(
        [&](const auto& node) -> ast::ExprPtr {
            using T = std::decay_t<decltype(node)>;
            auto out = make(location);
            if constexpr (std::is_same_v<T, interpreter::PlaceholderValue>) {
                // A placeholder reifies to the EXPRESSION it stands for, not
                // to a value — that is what lets a collapsed builder keep a
                // runtime reference in the middle of an otherwise-literal
                // result.
                if (!context.placeholders || node.index >= context.placeholders->size() ||
                    !(*context.placeholders)[node.index]) {
                    failure = {
                        diag::Code::ConstantNotInlinablePlaceholder, {{"placeholder", node.name}}};
                    return nullptr;
                }
                // `clone` takes the owning pointer; borrow the node into one and
                // release it again so the original AST keeps its owner.
                auto borrowed =
                    ast::ExprPtr(const_cast<ast::Expr*>((*context.placeholders)[node.index]));
                auto copy = ast::clone(borrowed);
                (void)borrowed.release();
                for (const auto& conversion : node.retags) {
                    auto target = make(location);
                    target->kind = ast::UpperIdentifier{conversion};
                    ast::MethodCall call;
                    call.receiver = std::move(copy);
                    call.method = "as";
                    call.args.push_back(std::move(target));
                    call.parenthesized = true;
                    copy = make(location);
                    copy->kind = std::move(call);
                }
                return copy;
            } else if constexpr (std::is_same_v<T, interpreter::UnitValue>) {
                out->kind = ast::TupleExpr{}; // `()`
            } else if constexpr (std::is_same_v<T, interpreter::IntValue>) {
                out->kind = ast::IntLiteral{std::to_string(node.value)};
            } else if constexpr (std::is_same_v<T, interpreter::BigIntValue>) {
                // Through decimal text, so arbitrary precision survives —
                // never via int64_t.
                out->kind = ast::IntLiteral{node.value.get_str()};
            } else if constexpr (std::is_same_v<T, interpreter::FloatValue>) {
                // to_string would clamp to 6 decimals; round-trip precisely.
                std::string text = std::to_string(node.value);
                {
                    char buffer[40];
                    std::snprintf(buffer, sizeof(buffer), "%.17g", node.value);
                    text = buffer;
                }
                // A Float literal must still LOOK like one after reification.
                if (text.find('.') == std::string::npos && text.find('e') == std::string::npos &&
                    text.find("inf") == std::string::npos &&
                    text.find("nan") == std::string::npos) {
                    text += ".0";
                }
                out->kind = ast::FloatLiteral{text};
            } else if constexpr (std::is_same_v<T, interpreter::StringValue>) {
                // interpolating=false: the text is already the final value, so
                // a `${...}` inside it must NOT be re-expanded at runtime.
                ast::StringLiteral literal;
                literal.value = node.value;
                literal.interpolating = false;
                out->kind = std::move(literal);
            } else if constexpr (std::is_same_v<T, interpreter::CharValue>) {
                out->kind = ast::CharLiteral{node.value};
            } else if constexpr (std::is_same_v<T, interpreter::BoolValue>) {
                out->kind = ast::BoolLiteral{node.value};
            } else if constexpr (std::is_same_v<T, interpreter::AtomValue>) {
                out->kind = ast::AtomLiteral{node.name};
            } else if constexpr (std::is_same_v<T, interpreter::ListValue>) {
                ast::ListExpr list;
                // A compiled value can contain runtime placeholders of
                // different types, as in SQL parameters [userId, after].
                // Such a list is already typed by the value's destination
                // (usually [Any]); asking the literal to infer one element
                // type rejects an otherwise valid collapsed expression.
                if (node.elements.size() > 1) {
                    const auto first = node.elements.front()->data.index();
                    for (const auto& element : node.elements) {
                        if (std::holds_alternative<interpreter::PlaceholderValue>(element->data) ||
                            element->data.index() != first) {
                            list.anyElements = true;
                            break;
                        }
                    }
                }
                for (const auto& element : node.elements) {
                    auto lowered = valueToLiteral(element, location, failure, context, inner);
                    if (!lowered) {
                        return nullptr;
                    }
                    list.elements.push_back(std::move(lowered));
                }
                out->kind = std::move(list);
            } else if constexpr (std::is_same_v<T, interpreter::TupleValue>) {
                ast::TupleExpr tuple;
                for (std::size_t i = 0; i < node.elements.size(); i++) {
                    auto lowered = valueToLiteral(
                        node.elements[i], location, failure, context, partCode(parts, i));
                    if (!lowered) {
                        return nullptr;
                    }
                    tuple.elements.push_back(std::move(lowered));
                }
                out->kind = std::move(tuple);
            } else if constexpr (std::is_same_v<T, interpreter::MapValue>) {
                ast::MapExpr map;
                for (const auto& [key, mapped] : node.entries) {
                    auto loweredKey =
                        valueToLiteral(key, location, failure, context, partCode(parts, 0));
                    if (!loweredKey) {
                        return nullptr;
                    }
                    auto loweredValue =
                        valueToLiteral(mapped, location, failure, context, partCode(parts, 1));
                    if (!loweredValue) {
                        return nullptr;
                    }
                    map.entries.push_back(
                        ast::MapEntry{std::move(loweredKey), std::move(loweredValue)});
                }
                out->kind = std::move(map);
            } else if constexpr (std::is_same_v<T, interpreter::RecordValue>) {
                ast::RecordConstruction record;
                // The value carries the module-qualified identity
                // (`Boxes.Box`); the layout table is keyed by the name as
                // declared. Fall back to the last segment so the reified
                // literal gets DECLARATION order rather than the alphabetical
                // unknown-type tail.
                record.typeName = node.typeName;
                if (context.layouts && !context.layouts->count(record.typeName)) {
                    if (const auto dot = record.typeName.rfind('.'); dot != std::string::npos) {
                        if (const auto bare = record.typeName.substr(dot + 1);
                            context.layouts->count(bare)) {
                            record.typeName = bare;
                        }
                    }
                }
                // DECLARATION order, because a record is a tuple on BEAM and
                // the order here can BE the tuple layout: lowering's main path
                // looks each written field up by name, but its `records.find`
                // MISS path falls back to "fields as written", positionally.
                // Emitting declared order makes written order and layout
                // coincide, so that fallback cannot corrupt anything.
                //
                // Falling back to ALPHABETICAL for a type with no known layout
                // — rather than the map's own order — because RecordValue's
                // fields are an unordered_map, and an unstable order would
                // make identical builds emit different code.
                std::vector<const std::string*> names;
                names.reserve(node.fields.size());
                if (context.layouts) {
                    const auto declared = context.layouts->find(record.typeName);
                    if (declared != context.layouts->end()) {
                        for (const auto& field : declared->second) {
                            if (node.fields.count(field)) {
                                names.push_back(&field);
                            }
                        }
                    }
                }
                // Anything the layout did not account for (and every field, if
                // the type is unknown) keeps the reproducible alphabetical
                // tail rather than being dropped.
                std::vector<const std::string*> extra;
                for (const auto& [field, _] : node.fields) {
                    bool listed = false;
                    for (const auto* seen : names) {
                        if (*seen == field) {
                            listed = true;
                            break;
                        }
                    }
                    if (!listed) {
                        extra.push_back(&field);
                    }
                }
                std::sort(
                    extra.begin(), extra.end(),
                    [](const std::string* a, const std::string* b) { return *a < *b; });
                names.insert(names.end(), extra.begin(), extra.end());
                // The record's own identity, as the value carries it.
                const std::unordered_map<std::string, std::string>* fieldRetags = nullptr;
                if (context.retags) {
                    if (const auto found = context.retags->find(node.typeName);
                        found != context.retags->end()) {
                        fieldRetags = &found->second;
                    }
                }
                for (const auto* field : names) {
                    std::string_view fieldRetag;
                    if (fieldRetags) {
                        if (const auto found = fieldRetags->find(*field);
                            found != fieldRetags->end()) {
                            fieldRetag = found->second;
                        }
                    }
                    auto lowered = valueToLiteral(
                        node.fields.at(*field), location, failure, context, fieldRetag);
                    if (!lowered) {
                        return nullptr;
                    }
                    record.fields.emplace_back(*field, std::move(lowered));
                }
                out->kind = std::move(record);
            } else if constexpr (std::is_same_v<T, interpreter::VariantValue>) {
                // An optional's `Just` holds what the optional is of.
                const auto payload = node.args.size() == 1 ? inner : std::string_view{};
                // A nullary variant is just its name (`None`); one with a
                // payload is a constructor call (`Just(3)`).
                // Written with its module where one is known, the way the
                // parser reads `Harmat.Column.Characters`: a chain of calls
                // on the module path, ending in the constructor.
                std::string owner;
                if (context.modules) {
                    const auto found = context.modules->find(node.parentType);
                    if (found != context.modules->end()) {
                        owner = found->second;
                    }
                }
                if (!owner.empty()) {
                    ast::ExprPtr path;
                    std::size_t start = 0;
                    for (;;) {
                        const auto dot = owner.find('.', start);
                        auto part = owner.substr(
                            start, dot == std::string::npos ? std::string::npos : dot - start);
                        auto step = std::make_unique<ast::Expr>();
                        step->location = location;
                        if (!path) {
                            step->kind = ast::UpperIdentifier{std::move(part)};
                        } else {
                            ast::MethodCall call;
                            call.receiver = std::move(path);
                            call.method = std::move(part);
                            step->kind = std::move(call);
                        }
                        path = std::move(step);
                        if (dot == std::string::npos) {
                            break;
                        }
                        start = dot + 1;
                    }
                    ast::MethodCall constructor;
                    constructor.receiver = std::move(path);
                    constructor.method = node.tag;
                    constructor.parenthesized = !node.args.empty();
                    constructor.reifiedConstructor = true;
                    for (const auto& arg : node.args) {
                        auto lowered = valueToLiteral(arg, location, failure, context, payload);
                        if (!lowered) {
                            return nullptr;
                        }
                        constructor.args.push_back(std::move(lowered));
                    }
                    out->kind = std::move(constructor);
                } else if (node.args.empty()) {
                    out->kind = ast::UpperIdentifier{node.tag, true};
                } else {
                    ast::FunctionCall call;
                    call.name = node.tag;
                    call.reifiedConstructor = true;
                    for (const auto& arg : node.args) {
                        auto lowered = valueToLiteral(arg, location, failure, context, payload);
                        if (!lowered) {
                            return nullptr;
                        }
                        call.args.push_back(std::move(lowered));
                    }
                    out->kind = std::move(call);
                }
            } else {
                failure = {
                    diag::Code::ConstantNotInlinableNoLiteral, {{"type", value->typeName()}}};
                return nullptr;
            }
            return out;
        },
        value->data);
}

auto valueToLiteral(
    const ValuePtr& value,
    const SourceLocation& location,
    std::string& error,
    const ReifyContext& context,
    std::string_view retag) -> ast::ExprPtr {
    ReifyFailure failure;
    auto literal = valueToLiteral(value, location, failure, context, retag);
    if (!literal) {
        error = failure.reason();
    }
    return literal;
}

auto ReifyFailure::reason() const -> std::string {
    const auto value = [&](const char* slot) {
        for (const auto& [name, text] : args) {
            if (name == slot) {
                return text;
            }
        }
        return std::string{};
    };
    switch (code) {
        case diag::Code::ConstantNotInlinableNoValue: return "no value";
        case diag::Code::ConstantNotInlinablePlaceholder:
            return "`" + value("placeholder") +
                   "` is not known at compile time and has no expression to fall back on";
        case diag::Code::ConstantNotInlinableNoLiteral:
            return "a " + value("type") + " has no literal form";
        default: return {};
    }
}

} // namespace kex::compiled
