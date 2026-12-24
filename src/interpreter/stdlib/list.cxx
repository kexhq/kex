#include "../evaluator.hxx"
#include "../../common/well_known.hxx"
#include "lazy.hxx"
#include <algorithm>
#include <functional>
#include <memory>

namespace kex::interpreter {

auto Evaluator::registerListBuiltins() -> void {
    defineModule("List");
    defineModule("Tuple");
    defineModule("Range");

    auto reg = [this](const std::string& name, NativeFunc fn) {
        defineIntrinsic("List." + name, std::move(fn));
    };

    // Captured by value in every lambda below — rangeToList and getElements
    // are local stack variables that vanish when registerListBuiltins returns.
    // All lambdas that need them must capture by value, not by reference.
    auto rangeToList = [](const RangeValue& r) -> std::vector<ValuePtr> {
        return rangeElements(r);
    };

    auto getElements = [rangeToList](const ValuePtr& val) -> std::vector<ValuePtr> {
        if (auto* list = std::get_if<ListValue>(&val->data)) {
            return list->elements.toVector();
        }
        if (auto* range = std::get_if<RangeValue>(&val->data)) {
            return rangeToList(*range);
        }
        return {};
    };

    // Two arities, two answers: `get(i)` is the partial form and wraps in
    // `Just` — it is what `xs[i]` desugars to, and what `Map.get` has always
    // done — while `get(i, default)` is the total one and hands the element
    // back bare.
    reg("get", [getElements](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::none();
        }
        bool total = args.size() >= 3;
        auto fallback = [&] { return total ? args[2] : Value::none(); };
        auto* idx = std::get_if<IntValue>(&args[1]->data);
        if (!idx || idx->value < 0) {
            return fallback();
        }
        auto i = static_cast<size_t>(idx->value);
        auto elems = getElements(args[0]);
        if (i >= elems.size()) {
            return fallback();
        }
        return total ? elems[i] : Value::just(elems[i]);
    });

    // A tuple is not a list — its arity is part of its type — so the List
    // methods do not apply to one. `items` is the explicit conversion, and
    // the only way to walk a tuple generically without reaching for
    // `BEAM.erlang.tuple_to_list`.
    defineIntrinsic("Tuple.items", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::list({});
        }
        if (auto* tuple = std::get_if<TupleValue>(&args[0]->data)) {
            return Value::list(tuple->elements);
        }
        return Value::list({});
    });

    // `list.at(i)` — the element in `Just`, or `None` past either end.
    reg("at", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::none();
        }
        auto* list = std::get_if<ListValue>(&args[0]->data);
        auto* idx = std::get_if<IntValue>(&args[1]->data);
        if (!list || !idx || idx->value < 0) {
            return Value::none();
        }
        const auto i = static_cast<size_t>(idx->value);
        return i < list->elements.size() ? Value::just(list->elements[i]) : Value::none();
    });

    reg("reverse", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::list({});
        }
        auto* list = std::get_if<ListValue>(&args[0]->data);
        if (!list) {
            return args[0];
        }
        return Value::sharedList(list->elements.reversed());
    });

    reg("push", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return args.empty() ? Value::list({}) : args[0];
        }
        if (auto* list = std::get_if<ListValue>(&args[0]->data)) {
            auto newList = list->elements.toVector();
            newList.push_back(args[1]);
            return Value::list(std::move(newList));
        }
        return args[0];
    });

    reg("map", [getElements](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::list({});
        }
        // A stream reaching the generic `map` stays lazy — same implementation
        // the Stream domain registers, so the two cannot drift apart.
        if (auto* stream = std::get_if<StreamValue>(&args[0]->data)) {
            auto* fn = std::get_if<FunctionValue>(&args[1]->data);
            if (!fn || !fn->native) {
                return Value::list({});
            }
            return lazy::streamValue(lazy::mapStream(stream->cell, fn->native));
        }
        if (auto* feed = std::get_if<FeedValue>(&args[0]->data)) {
            auto* fn = std::get_if<FunctionValue>(&args[1]->data);
            if (!fn || !fn->native) {
                return Value::list({});
            }
            return lazy::mapFeed(feed->state, fn->native);
        }
        auto elems = getElements(args[0]);
        auto* fn = std::get_if<FunctionValue>(&args[1]->data);
        if (!fn || !fn->native) {
            return Value::list({});
        }
        std::vector<ValuePtr> result;
        for (const auto& elem : elems) {
            result.push_back(fn->native({elem}));
        }
        return Value::list(std::move(result));
    });

    reg("filter", [getElements](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::list({});
        }
        if (auto* stream = std::get_if<StreamValue>(&args[0]->data)) {
            auto* fn = std::get_if<FunctionValue>(&args[1]->data);
            if (!fn || !fn->native) {
                return Value::list({});
            }
            return lazy::streamValue(lazy::filterStream(stream->cell, fn->native));
        }
        if (auto* feed = std::get_if<FeedValue>(&args[0]->data)) {
            auto* fn = std::get_if<FunctionValue>(&args[1]->data);
            if (!fn || !fn->native) {
                return Value::list({});
            }
            return lazy::filterFeed(feed->state, fn->native);
        }
        auto elems = getElements(args[0]);
        auto* fn = std::get_if<FunctionValue>(&args[1]->data);
        if (!fn || !fn->native) {
            return Value::list({});
        }
        std::vector<ValuePtr> result;
        for (const auto& elem : elems) {
            if (fn->native({elem})->isTrue()) {
                result.push_back(elem);
            }
        }
        return Value::list(std::move(result));
    });

    reg("reject", [getElements](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::list({});
        }
        auto elems = getElements(args[0]);
        auto* fn = std::get_if<FunctionValue>(&args[1]->data);
        if (!fn || !fn->native) {
            return Value::list({});
        }
        std::vector<ValuePtr> result;
        for (const auto& elem : elems) {
            if (!fn->native({elem})->isTrue()) {
                result.push_back(elem);
            }
        }
        return Value::list(std::move(result));
    });

    // foldLeft — the intrinsic backing for Enumerable.reduce (Kex.Intrinsic.List.
    // foldLeft). It uses an accumulator-first reducer, exposed under the
    // primitive name so the prelude's reduce is a thin intrinsic wrapper on
    // both backends.
    reg("foldLeft", [getElements](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 3) {
            return Value::none();
        }
        auto elems = getElements(args[0]);
        auto* fn = std::get_if<FunctionValue>(&args[2]->data);
        if (!fn || !fn->native) {
            return args[1];
        }
        auto acc = args[1];
        for (const auto& elem : elems) {
            acc = fn->native({acc, elem});
        }
        return acc;
    });

    defineIntrinsic("Range.bounds", [](std::vector<ValuePtr> args) -> ValuePtr {
        const auto& range = std::get<RangeValue>(args.at(0)->data);
        auto low = range.lower    ? range.lower
                   : range.isChar ? Value::character(static_cast<char32_t>(range.start))
                                  : Value::integer(range.start);
        auto high = range.upper    ? range.upper
                    : range.isChar ? Value::character(static_cast<char32_t>(range.end))
                                   : Value::integer(range.end);
        return Value::tuple({low, high});
    });

    // Kex.Intrinsic.Range.items — the range's elements as a real list.
    // Backs the prelude's Range `items` (src/stdlib/range.kex).
    defineIntrinsic("Range.items", [rangeToList](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::list({});
        }
        if (auto* range = std::get_if<RangeValue>(&args[0]->data)) {
            return Value::list(rangeToList(*range));
        }
        if (std::holds_alternative<ListValue>(args[0]->data)) {
            return args[0];
        }
        return Value::list({});
    });

    // Kex.Intrinsic.Range.step: 1 for `a..b`, otherwise what `by` set.
    defineIntrinsic("Range.step", [](std::vector<ValuePtr> args) -> ValuePtr {
        return Value::integer(std::get<RangeValue>(args.at(0)->data).step);
    });

    // Kex.Intrinsic.Range.by: the range with its step replaced. The step's
    // sign is the direction.
    defineIntrinsic("Range.by", [](std::vector<ValuePtr> args) -> ValuePtr {
        auto range = std::get<RangeValue>(args.at(0)->data);
        const auto step = std::get<IntValue>(args.at(1)->data).value;
        if (step == 0) {
            throw ProgramError("a range's step cannot be 0");
        }
        if (range.lower) {
            throw ProgramError("Float ranges cannot be stepped");
        }
        range.step = step;
        auto result = std::make_shared<Value>();
        result->data = std::move(range);
        return result;
    });

    // Kex.Intrinsic.Range.reverse: the same elements in the opposite order,
    // as a range starting at the last element the step reaches.
    defineIntrinsic("Range.reverse", [](std::vector<ValuePtr> args) -> ValuePtr {
        auto range = std::get<RangeValue>(args.at(0)->data);
        if (range.lower) {
            throw ProgramError("Float ranges cannot be enumerated");
        }
        if (const auto n = rangeLength(range); n > 0) {
            const auto last = range.start + (n - 1) * range.step;
            range.end = range.start;
            range.start = last;
            range.step = -range.step;
        }
        auto result = std::make_shared<Value>();
        result->data = std::move(range);
        return result;
    });

    // Kex.Intrinsic.Range.member: whether a value is one of the elements.
    defineIntrinsic("Range.member", [](std::vector<ValuePtr> args) -> ValuePtr {
        const auto& range = std::get<RangeValue>(args.at(0)->data);
        int64_t code = 0;
        if (auto* i = std::get_if<IntValue>(&args.at(1)->data); i && !range.isChar) {
            code = i->value;
        } else if (auto* c = std::get_if<CharValue>(&args.at(1)->data); c && range.isChar) {
            code = static_cast<int64_t>(c->value);
        } else {
            return Value::boolean(false);
        }
        const auto offset = code - range.start;
        return Value::boolean(
            !range.lower && offset % range.step == 0 && offset / range.step >= 0 &&
            offset / range.step < rangeLength(range));
    });

    reg("each", [getElements](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::tuple({});
        }
        auto* fn = std::get_if<FunctionValue>(&args[1]->data);
        if (!fn || !fn->native) {
            return Value::tuple({});
        }
        if (auto* map = std::get_if<MapValue>(&args[0]->data)) {
            for (const auto& [k, v] : map->entries) {
                fn->native({k, v});
            }
            return Value::tuple({});
        }
        auto elems = getElements(args[0]);
        for (const auto& elem : elems) {
            fn->native({elem});
        }
        return Value::tuple({});
    });

    reg("find", [getElements](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::none();
        }
        auto elems = getElements(args[0]);
        auto* fn = std::get_if<FunctionValue>(&args[1]->data);
        if (!fn || !fn->native) {
            return Value::none();
        }
        for (const auto& elem : elems) {
            if (fn->native({elem})->isTrue()) {
                return Value::just(elem);
            }
        }
        return Value::none();
    });

    reg("join", [getElements](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::string("");
        }
        auto elems = getElements(args[0]);
        std::string sep;
        if (args.size() >= 2) {
            if (auto* s = std::get_if<StringValue>(&args[1]->data)) {
                sep = s->value;
            }
        }
        std::string result;
        for (size_t i = 0; i < elems.size(); i++) {
            if (i > 0) {
                result += sep;
            }
            auto text = elems[i]->toString();
            refuseOversizedAtCompileTime(result.size() + sep.size() + text.size());
            result += text;
        }
        return Value::string(result);
    });

    reg("first", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::none();
        }
        if (auto* list = std::get_if<ListValue>(&args[0]->data)) {
            if (list->elements.empty()) {
                return Value::none();
            }
            return Value::just(list->elements[0]);
        }
        if (auto* range = std::get_if<RangeValue>(&args[0]->data)) {
            const auto elems = rangeElements(*range);
            return elems.empty() ? Value::none() : Value::just(elems.front());
        }
        return Value::none();
    });

    reg("last", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::none();
        }
        if (auto* list = std::get_if<ListValue>(&args[0]->data)) {
            if (list->elements.empty()) {
                return Value::none();
            }
            return Value::just(list->elements.back());
        }
        if (auto* range = std::get_if<RangeValue>(&args[0]->data)) {
            const auto elems = rangeElements(*range);
            return elems.empty() ? Value::none() : Value::just(elems.back());
        }
        return Value::none();
    });

    // count([X]) -> Integer           — element count
    // count(Map) -> Integer           — entry count
    // count(Range) -> Integer         — range size
    // count([X], X->Bool) -> Integer  — filtered count
    reg("count", [getElements](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::integer(0);
        }
        if (auto* map = std::get_if<MapValue>(&args[0]->data)) {
            return Value::integer(static_cast<int64_t>(map->entries.size()));
        }
        if (auto* range = std::get_if<RangeValue>(&args[0]->data); range && !range->lower) {
            return Value::integer(rangeLength(*range));
        }
        auto elems = getElements(args[0]);
        if (args.size() < 2) {
            return Value::integer(static_cast<int64_t>(elems.size()));
        }
        auto* fn = std::get_if<FunctionValue>(&args[1]->data);
        if (!fn || !fn->native) {
            return Value::integer(0);
        }
        int64_t c = 0;
        for (const auto& elem : elems) {
            if (fn->native({elem})->isTrue()) {
                c++;
            }
        }
        return Value::integer(c);
    });

    // Kex.Intrinsic.List.length — the low-level length intrinsic backing
    // the prelude's `count` wrapper. Works on lists and maps.
    reg("length", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::integer(0);
        }
        if (auto* list = std::get_if<ListValue>(&args[0]->data)) {
            return Value::integer(static_cast<int64_t>(list->elements.size()));
        }
        if (auto* map = std::get_if<MapValue>(&args[0]->data)) {
            return Value::integer(static_cast<int64_t>(map->entries.size()));
        }
        return Value::integer(0);
    });

    // Kex.Intrinsic.List.member(elem, container) — element membership check.
    // Backs the prelude's `contains?` and `in?` wrappers.
    reg("member", [rangeToList](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::boolean(false);
        }
        auto& elem = args[0];
        auto& container = args[1];
        if (auto* list = std::get_if<ListValue>(&container->data)) {
            for (const auto& e : list->elements) {
                if (valuesEqual(e, elem)) {
                    return Value::boolean(true);
                }
            }
        }
        if (auto* range = std::get_if<RangeValue>(&container->data)) {
            auto elems = rangeToList(*range);
            for (const auto& e : elems) {
                if (valuesEqual(e, elem)) {
                    return Value::boolean(true);
                }
            }
        }
        return Value::boolean(false);
    });

    reg("take", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::list({});
        }
        auto* list = std::get_if<ListValue>(&args[0]->data);
        if (!list) {
            return Value::list({});
        }
        auto cnt = clampedCount(args[1], list->elements.size());
        return Value::sharedList(list->elements.take(cnt));
    });

    reg("drop", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::list({});
        }
        auto* list = std::get_if<ListValue>(&args[0]->data);
        if (!list) {
            return Value::list({});
        }
        auto skip = clampedCount(args[1], list->elements.size());
        // `rest` is `drop(1)`: a window onto the same buffer, so a recursion
        // on `xs.rest` walks a list in linear time.
        return Value::sharedList(list->elements.drop(skip));
    });

    reg("zip", [getElements](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::list({});
        }
        auto a = getElements(args[0]);
        auto b = getElements(args[1]);
        auto len = std::min(a.size(), b.size());
        std::vector<ValuePtr> result;
        for (size_t i = 0; i < len; i++) {
            result.push_back(Value::tuple({a[i], b[i]}));
        }
        return Value::list(std::move(result));
    });

    reg("flatten", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::list({});
        }
        auto* list = std::get_if<ListValue>(&args[0]->data);
        if (!list) {
            return Value::list({});
        }
        std::vector<ValuePtr> result;
        for (const auto& elem : list->elements) {
            if (auto* inner = std::get_if<ListValue>(&elem->data)) {
                for (const auto& e : inner->elements) {
                    result.push_back(e);
                }
            } else {
                result.push_back(elem);
            }
        }
        return Value::list(std::move(result));
    });

    reg("uniq", [getElements](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::list({});
        }
        auto elems = getElements(args[0]);
        std::vector<ValuePtr> result;
        for (const auto& elem : elems) {
            bool found = false;
            for (const auto& seen : result) {
                if (valuesEqual(seen, elem)) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                result.push_back(elem);
            }
        }
        return Value::list(std::move(result));
    });

    reg("splitAt", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::tuple({Value::list({}), Value::list({})});
        }
        auto* list = std::get_if<ListValue>(&args[0]->data);
        if (!list) {
            return Value::tuple({Value::list({}), Value::list({})});
        }
        auto at = clampedCount(args[1], list->elements.size());
        return Value::tuple(
            {Value::sharedList(list->elements.take(at)),
             Value::sharedList(list->elements.drop(at))});
    });

    reg("partition", [getElements](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::tuple({Value::list({}), Value::list({})});
        }
        auto elems = getElements(args[0]);
        auto* fn = std::get_if<FunctionValue>(&args[1]->data);
        if (!fn || !fn->native) {
            return Value::tuple({Value::list({}), Value::list({})});
        }
        std::vector<ValuePtr> yes, no;
        for (const auto& elem : elems) {
            if (fn->native({elem})->isTrue()) {
                yes.push_back(elem);
            } else {
                no.push_back(elem);
            }
        }
        return Value::tuple({Value::list(std::move(yes)), Value::list(std::move(no))});
    });

    reg("indexOf", [getElements](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::none();
        }
        auto elems = getElements(args[0]);
        for (size_t i = 0; i < elems.size(); i++) {
            if (valuesEqual(elems[i], args[1])) {
                return Value::just(Value::integer(static_cast<int64_t>(i)));
            }
        }
        return Value::none();
    });

    reg("any?", [getElements](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::boolean(false);
        }
        auto elems = getElements(args[0]);
        auto* fn = std::get_if<FunctionValue>(&args[1]->data);
        if (!fn || !fn->native) {
            return Value::boolean(false);
        }
        for (const auto& elem : elems) {
            if (fn->native({elem})->isTrue()) {
                return Value::boolean(true);
            }
        }
        return Value::boolean(false);
    });

    reg("all?", [getElements](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::boolean(true);
        }
        auto elems = getElements(args[0]);
        auto* fn = std::get_if<FunctionValue>(&args[1]->data);
        if (!fn || !fn->native) {
            return Value::boolean(true);
        }
        for (const auto& elem : elems) {
            if (!fn->native({elem})->isTrue()) {
                return Value::boolean(false);
            }
        }
        return Value::boolean(true);
    });

    // Held by a shared_ptr rather than written as a plain lambda: tuples and
    // lists compare element by element, so the comparison calls itself, and
    // the builtins below keep it alive long after this function returns.
    using Comparison = std::function<std::string(const ValuePtr&, const ValuePtr&)>;
    auto self = std::make_shared<Comparison>();
    auto compareVia = [self](const ValuePtr& a, const ValuePtr& b) { return (*self)(a, b); };
    // The comparison reaches itself through a plain pointer: a copy of
    // `compareVia` in it would hold `self` from inside `self`, a cycle that
    // never frees. Whoever calls it holds `self`, so the pointer stays valid.
    *self = [this, recurse = self.get()](const ValuePtr& a, const ValuePtr& b) -> std::string {
        ensureStackFor("order");
        // Tuples and lists order lexicographically, a shorter prefix first:
        // the term order BEAM sorts them by. Without this every pair compared
        // Equal and `.sort` left the list alone.
        auto lexicographic = [recurse](const auto& xs, const auto& ys) -> std::string {
            for (size_t i = 0; i < xs.size() && i < ys.size(); ++i) {
                auto r = (*recurse)(xs[i], ys[i]);
                if (r != names::kOrderingEqual) {
                    return r;
                }
            }
            return xs.size() < ys.size()
                       ? names::kOrderingLess
                       : (xs.size() > ys.size() ? names::kOrderingGreater : names::kOrderingEqual);
        };
        if (auto* at = std::get_if<TupleValue>(&a->data)) {
            if (auto* bt = std::get_if<TupleValue>(&b->data)) {
                return lexicographic(at->elements, bt->elements);
            }
        }
        if (auto* al = std::get_if<ListValue>(&a->data)) {
            if (auto* bl = std::get_if<ListValue>(&b->data)) {
                return lexicographic(al->elements, bl->elements);
            }
        }
        if (auto* ab = std::get_if<BoolValue>(&a->data)) {
            if (auto* bb = std::get_if<BoolValue>(&b->data)) {
                return ab->value == bb->value
                           ? names::kOrderingEqual
                           : (bb->value ? names::kOrderingLess : names::kOrderingGreater);
            }
        }
        if (auto* ai = std::get_if<IntValue>(&a->data)) {
            if (auto* bi = std::get_if<IntValue>(&b->data)) {
                return ai->value < bi->value ? names::kOrderingLess
                                             : (ai->value > bi->value ? names::kOrderingGreater
                                                                      : names::kOrderingEqual);
            }
        }
        if (auto* af = std::get_if<FloatValue>(&a->data)) {
            if (auto* bf = std::get_if<FloatValue>(&b->data)) {
                return af->value < bf->value ? names::kOrderingLess
                                             : (af->value > bf->value ? names::kOrderingGreater
                                                                      : names::kOrderingEqual);
            }
        }
        // One numeric tower: an Integer and a Float compare by value, the same
        // promotion `<` performs. Without this a mixed list fell through to
        // the record/variant path below, answered "" for every pair — read as
        // "not Less" — and came back UNSORTED, while BEAM sorted it.
        // Bignums compare exactly; only a mixed pair goes through double.
        {
            auto ai = asInteger(a);
            auto bi = asInteger(b);
            if (ai && bi) {
                return *ai < *bi ? names::kOrderingLess
                                 : (*ai > *bi ? names::kOrderingGreater : names::kOrderingEqual);
            }
            auto asDouble = [](const ValuePtr& v) -> std::optional<double> {
                if (auto* f = std::get_if<FloatValue>(&v->data)) {
                    return f->value;
                }
                if (auto i = asInteger(v)) {
                    return nearestDouble(*i);
                }
                return std::nullopt;
            };
            auto ad = asDouble(a);
            auto bd = asDouble(b);
            if (ad && bd) {
                return *ad < *bd ? names::kOrderingLess
                                 : (*ad > *bd ? names::kOrderingGreater : names::kOrderingEqual);
            }
        }
        if (auto* as = std::get_if<StringValue>(&a->data)) {
            if (auto* bs = std::get_if<StringValue>(&b->data)) {
                return as->value < bs->value ? names::kOrderingLess
                                             : (as->value > bs->value ? names::kOrderingGreater
                                                                      : names::kOrderingEqual);
            }
        }
        if (auto* ac = std::get_if<CharValue>(&a->data)) {
            if (auto* bc = std::get_if<CharValue>(&b->data)) {
                return ac->value < bc->value ? names::kOrderingLess
                                             : (ac->value > bc->value ? names::kOrderingGreater
                                                                      : names::kOrderingEqual);
            }
        }
        // Byte by byte, a prefix first: Binary's `compare` and BEAM's term
        // order (kexhq/kex#852).
        if (auto* ab = std::get_if<BinaryValue>(&a->data)) {
            if (auto* bb = std::get_if<BinaryValue>(&b->data)) {
                return ab->bytes < bb->bytes ? names::kOrderingLess
                                             : (ab->bytes > bb->bytes ? names::kOrderingGreater
                                                                      : names::kOrderingEqual);
            }
        }
        auto dispatchCompare = [&](const std::string& typeName) -> std::string {
            try {
                auto r = callFunction(typeName + "." + names::kCompareFunction, {a, b}, {}, {});
                if (auto* var = std::get_if<VariantValue>(&r->data)) {
                    return var->tag;
                }
            } catch (...) {}
            return "";
        };
        if (auto* var = std::get_if<VariantValue>(&a->data)) {
            auto r = dispatchCompare(var->tag);
            // A `make Priority, implement: Comparable` registers its method
            // under the ADT's name, not under each constructor's — so a
            // variant has to ask its OWNING type. Without this every ADT
            // compared Equal and `.sort` silently left the list alone, while
            // BEAM used atom order (kexhq/kex#283).
            if (r.empty()) {
                if (auto parent = m_variantParent.find(var->tag); parent != m_variantParent.end()) {
                    r = dispatchCompare(parent->second);
                }
            }
            if (!r.empty()) {
                return r;
            }
        }
        // A plain number beside a value of a `Numeric` type is compared as one
        // of that type, as `<` between them is (kexhq/kex#1412).
        const auto isNumber = [](const ValuePtr& v) {
            return std::holds_alternative<FloatValue>(v->data) || asInteger(v).has_value();
        };
        const auto liftedInto = [&](const ValuePtr& number, const ValuePtr& like) -> ValuePtr {
            const auto* record = std::get_if<RecordValue>(&like->data);
            if (!record || !isNumber(number)) {
                return nullptr;
            }
            const std::vector<ValuePtr> args{like, number};
            const auto lift = resolveMethodName(like, names::kFromNumberFunction, &args);
            return lift == names::kFromNumberFunction ? nullptr : callFunction(lift, args, {}, {});
        };
        if (const auto left = liftedInto(a, b)) {
            return (*recurse)(left, b);
        }
        if (const auto right = liftedInto(b, a)) {
            return (*recurse)(a, right);
        }
        if (auto* rec = std::get_if<RecordValue>(&a->data)) {
            auto r = dispatchCompare(rec->typeName);
            if (!r.empty()) {
                return r;
            }
        }
        return names::kOrderingEqual;
    };

    reg("sort", [getElements, compareVia](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::list({});
        }
        auto elems = getElements(args[0]);
        if (elems.empty()) {
            return Value::list({});
        }

        // 2-arg form: sort(list, comparator), where comparator(a, b) answers
        // an Ordering, as `compare` does. `a` goes first when it is Less.
        if (args.size() >= 2) {
            auto* fn = std::get_if<FunctionValue>(&args[1]->data);
            if (fn && fn->native) {
                auto cmp = fn->native;
                std::stable_sort(
                    elems.begin(), elems.end(), [&cmp](const ValuePtr& a, const ValuePtr& b) {
                        auto r = cmp({a, b});
                        auto* var = std::get_if<VariantValue>(&r->data);
                        return var && var->tag == names::kOrderingLess;
                    });
                return Value::list(std::move(elems));
            }
        }

        // 1-arg form: natural order for primitives, or Comparable.compare for records
        std::stable_sort(
            elems.begin(), elems.end(), [&compareVia](const ValuePtr& a, const ValuePtr& b) {
                return compareVia(a, b) == names::kOrderingLess;
            });
        return Value::list(std::move(elems));
    });

    // `sortBy`'s (key, element) pairs by their keys alone, in `sort`'s order.
    reg("sortKeyed", [getElements, compareVia](std::vector<ValuePtr> args) -> ValuePtr {
        auto pairs = args.empty() ? std::vector<ValuePtr>{} : getElements(args[0]);
        const auto keyOf = [](const ValuePtr& pair) {
            return std::get<TupleValue>(pair->data).elements.at(0);
        };
        std::stable_sort(pairs.begin(), pairs.end(), [&](const ValuePtr& a, const ValuePtr& b) {
            return compareVia(keyOf(a), keyOf(b)) == names::kOrderingLess;
        });
        return Value::list(std::move(pairs));
    });

    reg("min", [getElements, compareVia](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::none();
        }
        auto elems = getElements(args[0]);
        if (elems.empty()) {
            return Value::none();
        }
        if (args.size() >= 2) {
            auto* fn = std::get_if<FunctionValue>(&args[1]->data);
            if (fn && fn->native) {
                auto keyOf = fn->native;
                auto result = elems[0];
                auto bestKey = keyOf({result});
                for (size_t i = 1; i < elems.size(); i++) {
                    auto k = keyOf({elems[i]});
                    if (compareVia(k, bestKey) == names::kOrderingLess) {
                        result = elems[i];
                        bestKey = k;
                    }
                }
                return Value::just(result);
            }
        }
        auto result = elems[0];
        for (size_t i = 1; i < elems.size(); i++) {
            if (compareVia(elems[i], result) == names::kOrderingLess) {
                result = elems[i];
            }
        }
        return Value::just(result);
    });

    reg("max", [getElements, compareVia](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::none();
        }
        auto elems = getElements(args[0]);
        if (elems.empty()) {
            return Value::none();
        }
        if (args.size() >= 2) {
            auto* fn = std::get_if<FunctionValue>(&args[1]->data);
            if (fn && fn->native) {
                auto keyOf = fn->native;
                auto result = elems[0];
                auto bestKey = keyOf({result});
                for (size_t i = 1; i < elems.size(); i++) {
                    auto k = keyOf({elems[i]});
                    if (compareVia(k, bestKey) == names::kOrderingGreater) {
                        result = elems[i];
                        bestKey = k;
                    }
                }
                return Value::just(result);
            }
        }
        auto result = elems[0];
        for (size_t i = 1; i < elems.size(); i++) {
            if (compareVia(elems[i], result) == names::kOrderingGreater) {
                result = elems[i];
            }
        }
        return Value::just(result);
    });

    // minBy/maxBy — the intrinsic backing for the prelude's `min { |x| key }`
    // and `max { |x| key }` (Kex.Intrinsic.List.minBy/maxBy): the element
    // whose key is smallest/largest, Just-wrapped, or None for [].
    auto extremeBy = [getElements, compareVia](
                         std::vector<ValuePtr>& args, const std::string& wins) -> ValuePtr {
        if (args.size() < 2) {
            return Value::none();
        }
        auto elems = getElements(args[0]);
        if (elems.empty()) {
            return Value::none();
        }
        auto* fn = std::get_if<FunctionValue>(&args[1]->data);
        if (!fn || !fn->native) {
            return Value::none();
        }
        auto keyOf = fn->native;
        auto result = elems[0];
        auto bestKey = keyOf({result});
        for (size_t i = 1; i < elems.size(); i++) {
            auto k = keyOf({elems[i]});
            if (compareVia(k, bestKey) == wins) {
                result = elems[i];
                bestKey = k;
            }
        }
        return Value::just(result);
    };
    reg("minBy", [extremeBy](std::vector<ValuePtr> args) -> ValuePtr {
        return extremeBy(args, names::kOrderingLess);
    });
    reg("maxBy", [extremeBy](std::vector<ValuePtr> args) -> ValuePtr {
        return extremeBy(args, names::kOrderingGreater);
    });

    auto numericSum = [](const std::vector<ValuePtr>& elems) -> ValuePtr {
        bool hasFloat = false;
        for (const auto& e : elems) {
            if (std::holds_alternative<FloatValue>(e->data)) {
                hasFloat = true;
                break;
            }
        }
        if (hasFloat) {
            double total = 0.0;
            for (const auto& e : elems) {
                if (auto* f = std::get_if<FloatValue>(&e->data)) {
                    total += f->value;
                } else if (auto i = asInteger(e)) {
                    total += nearestDouble(*i);
                }
            }
            return Value::floating(total);
        }
        mpz_class total = 0;
        for (const auto& e : elems) {
            if (auto i = asInteger(e)) {
                total += *i;
            }
        }
        return integerResult(total);
    };

    reg("sum", [getElements, numericSum](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::integer(0);
        }
        auto elems = getElements(args[0]);
        if (args.size() >= 2) {
            auto* fn = std::get_if<FunctionValue>(&args[1]->data);
            if (fn && fn->native) {
                std::vector<ValuePtr> mapped;
                mapped.reserve(elems.size());
                for (const auto& e : elems) {
                    mapped.push_back(fn->native({e}));
                }
                return numericSum(mapped);
            }
        }
        return numericSum(elems);
    });

    reg("product", [getElements](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::integer(1);
        }
        auto elems = getElements(args[0]);
        std::vector<ValuePtr> mapped;
        if (args.size() >= 2) {
            auto* fn = std::get_if<FunctionValue>(&args[1]->data);
            if (fn && fn->native) {
                mapped.reserve(elems.size());
                for (const auto& e : elems) {
                    mapped.push_back(fn->native({e}));
                }
                elems = mapped;
            }
        }
        bool hasFloat = false;
        for (const auto& e : elems) {
            if (std::holds_alternative<FloatValue>(e->data)) {
                hasFloat = true;
                break;
            }
        }
        if (hasFloat) {
            double total = 1.0;
            for (const auto& e : elems) {
                if (auto* f = std::get_if<FloatValue>(&e->data)) {
                    total *= f->value;
                } else if (auto i = asInteger(e)) {
                    total *= nearestDouble(*i);
                }
            }
            return Value::floating(total);
        }
        mpz_class total = 1;
        for (const auto& e : elems) {
            if (auto i = asInteger(e)) {
                total *= *i;
            }
        }
        return integerResult(total);
    });

    reg("flatMap", [getElements](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.size() < 2) {
            return Value::list({});
        }
        auto elems = getElements(args[0]);
        auto* fn = std::get_if<FunctionValue>(&args[1]->data);
        if (!fn || !fn->native) {
            return Value::list({});
        }
        std::vector<ValuePtr> result;
        for (const auto& elem : elems) {
            auto mapped = fn->native({elem});
            if (auto* inner = std::get_if<ListValue>(&mapped->data)) {
                for (const auto& e : inner->elements) {
                    result.push_back(e);
                }
            } else {
                result.push_back(mapped);
            }
        }
        return Value::list(std::move(result));
    });

    // inspected() — the pretty-printed representation of any value, as a
    // STRING (UFCS on all types). Named apart from `inspect`, which prints and
    // returns its INPUT so it can sit in a pipeline: both were called
    // `inspect`, so `[1, 2].inspect.count` answered 24 — the length of the
    // rendered string — rather than 2 (kexhq/kex#143).
    definePublic("inspected", [](std::vector<ValuePtr> args) -> ValuePtr {
        if (args.empty()) {
            return Value::string("()");
        }
        return Value::string(args[0]->inspect());
    });
}

} // namespace kex::interpreter
