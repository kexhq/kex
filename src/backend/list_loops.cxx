#include "list_loops.hxx"

#include "../ir/lower_internal.hxx"
#include "../ir/walk.hxx"
#include "whole_program.hxx"

#include <algorithm>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>

namespace kex::backend {

namespace {

using ir::Call;
using ir::Expr;
using ir::ExprPtr;

using Key = std::pair<std::string, std::size_t>;

// The list cell whose rest is not there yet; no name of a program is like it.
const std::string kLast = "list:last";
const std::string kNext = "list:next";
const std::string kRest = "list:rest";

auto expr(auto node) -> ExprPtr {
    auto out = std::make_unique<Expr>();
    out->node = std::move(node);
    return out;
}

// The function of the program that `e` calls, or null.
auto callOf(const Expr& e) -> const Call* {
    const auto* call = std::get_if<Call>(&e.node);
    return call && call->module.empty() ? call : nullptr;
}

auto keyOf(const Call& call) -> Key {
    return {call.name, call.args.size()};
}

auto calls(const Expr& e, const Key& function) -> bool {
    if (const auto* call = callOf(e); call && keyOf(*call) == function) {
        return true;
    }
    bool found = false;
    ir::forEachChild(
        e, [&](const ExprPtr& child) { found = found || (child && calls(*child, function)); });
    return found;
}

auto intrinsic(const std::string& name, std::vector<ExprPtr> args) -> ExprPtr {
    Call call;
    call.module = kIntrinsic;
    call.name = name;
    call.arity = static_cast<int>(args.size());
    call.args = std::move(args);
    return expr(std::move(call));
}

auto fillRest(ExprPtr rest) -> ExprPtr {
    std::vector<ExprPtr> args;
    args.push_back(ir::var(kLast));
    args.push_back(std::move(rest));
    return intrinsic("list.fillRest", std::move(args));
}

auto let(const std::string& name, ExprPtr value, ExprPtr body) -> ExprPtr {
    return expr(ir::Let{name, std::move(value), std::move(body), {}});
}

auto sequence(ExprPtr first, ExprPtr second) -> ExprPtr {
    ir::Seq seq;
    seq.exprs.push_back(std::move(first));
    seq.exprs.push_back(std::move(second));
    return expr(std::move(seq));
}

// What a function gives, and where: its tails.
class Tails {
public:
    explicit Tails(Key self) : m_self(std::move(self)) {}

    // Looks at the tails of `e`.
    auto look(const Expr& e) -> void {
        if (grows(e)) {
            m_grows = true;
        } else if (const auto* let = std::get_if<ir::Let>(&e.node)) {
            look(*let->body);
        } else if (const auto* seq = std::get_if<ir::Seq>(&e.node); seq && !seq->exprs.empty()) {
            look(*seq->exprs.back());
        } else if (const auto* match = std::get_if<ir::Match>(&e.node)) {
            for (const auto& clause : match->clauses) {
                look(*clause.body);
            }
        } else if (const auto* call = callOf(e)) {
            if (keyOf(*call) != m_self) {
                m_others.insert(keyOf(*call));
            }
        } else if (std::holds_alternative<ir::CallIndirect>(e.node)) {
            // It may lead back here, and must not add to the stack then.
            m_isSimple = false;
        } else if (
            (std::holds_alternative<ir::LetRec>(e.node) ||
             std::holds_alternative<ir::TryCatch>(e.node) ||
             std::holds_alternative<ir::Return>(e.node)) &&
            calls(e, m_self)) {
            m_isSimple = false;
        }
    }

    // `let rest = self(...) in [a, b | rest]`
    auto grows(const Expr& e) const -> bool {
        const auto* let = std::get_if<ir::Let>(&e.node);
        const auto* call = let && let->value ? callOf(*let->value) : nullptr;
        if (!call || keyOf(*call) != m_self) {
            return false;
        }
        const auto* list = std::get_if<ir::MakeList>(&let->body->node);
        const auto* rest =
            list && list->rest ? std::get_if<ir::Var>(&(*list->rest)->node) : nullptr;
        if (!rest || rest->name != let->name || list->elements.empty()) {
            return false;
        }
        for (const auto& element : list->elements) {
            if (ir::detail::mentionsVar(*element, let->name)) {
                return false;
            }
        }
        return true;
    }

    // Whether it builds a list from the front, and the functions it ends in.
    auto isListBuilder() const -> bool {
        return m_grows && m_isSimple;
    }
    auto others() const -> const std::set<Key>& {
        return m_others;
    }

private:
    Key m_self;
    std::set<Key> m_others;
    bool m_grows = false;
    bool m_isSimple = true;
};

class ListLoops {
public:
    explicit ListLoops(std::vector<ir::FunDef>& functions) : m_functions(functions) {
        for (const auto& function : functions) {
            auto& called = m_calls[key(function)];
            for (const auto& clause : function.clauses) {
                gatherCalls(*clause.body, called);
            }
        }
    }

    auto run() -> void {
        std::vector<ir::FunDef> entries;
        for (auto& function : m_functions) {
            if (isListBuilder(function)) {
                entries.push_back(entryOf(function));
                intoLoop(function);
            }
        }
        std::ranges::move(entries, std::back_inserter(m_functions));
    }

private:
    static auto key(const ir::FunDef& function) -> Key {
        return {function.name, static_cast<std::size_t>(function.arity)};
    }

    static auto gatherCalls(const Expr& e, std::set<Key>& called) -> void {
        if (const auto* call = callOf(e)) {
            called.insert(keyOf(*call));
        }
        ir::forEachChild(e, [&](const ExprPtr& child) {
            if (child) {
                gatherCalls(*child, called);
            }
        });
    }

    auto isListBuilder(const ir::FunDef& function) const -> bool {
        Tails tails(key(function));
        for (const auto& clause : function.clauses) {
            tails.look(*clause.body);
        }
        // Another it ends in is called before the cell is filled. One that comes
        // back here would add to the stack on each round.
        return tails.isListBuilder() && std::ranges::none_of(tails.others(), [&](const Key& each) {
                   return reaches(each, key(function));
               });
    }

    auto reaches(const Key& from, const Key& to) const -> bool {
        std::set<Key> seen{from};
        std::vector<Key> pending{from};
        while (!pending.empty()) {
            const auto next = pending.back();
            pending.pop_back();
            if (next == to) {
                return true;
            }
            if (const auto called = m_calls.find(next); called != m_calls.end()) {
                for (const auto& each : called->second) {
                    if (seen.insert(each).second) {
                        pending.push_back(each);
                    }
                }
            }
        }
        return false;
    }

    // The function under its own name, which starts the loop.
    static auto entryOf(const ir::FunDef& function) -> ir::FunDef {
        ir::FunDef entry;
        entry.name = function.name;
        entry.arity = function.arity;
        ir::FunClause clause;
        std::vector<ExprPtr> args;
        for (int i = 0; i < function.arity; i++) {
            const auto name = "arg" + std::to_string(i);
            auto param = named(name);
            const auto& first = function.clauses.front().params[i]->proven;
            if (std::ranges::all_of(function.clauses, [&](const auto& each) {
                    return each.params[i]->proven.type == first.type;
                })) {
                param->proven.type = first.type;
            }
            clause.params.push_back(std::move(param));
            args.push_back(ir::var(name));
        }
        args.push_back(ir::var(kLast));
        std::vector<ExprPtr> first;
        first.push_back(ir::lit(ir::LitKind::None, "none"));
        std::vector<ExprPtr> filled;
        filled.push_back(ir::var(kLast));
        const auto count = static_cast<int>(args.size());
        clause.body = backend::let(
            kLast, expr(ir::MakeList{std::move(first), std::nullopt}),
            sequence(
                expr(Call{"", loopName(function.name), count, std::move(args)}),
                intrinsic("list.filledRest", std::move(filled))));
        entry.clauses.push_back(std::move(clause));
        return entry;
    }

    static auto named(const std::string& name) -> ir::PatternPtr {
        auto pattern = std::make_unique<ir::Pattern>(ir::Pattern{ir::PatKind::Var});
        pattern->name = name;
        return pattern;
    }

    static auto loopName(const std::string& function) -> std::string {
        return function + " into";
    }

    static auto intoLoop(ir::FunDef& function) -> void {
        const Key self = key(function);
        const Tails tails(self);
        for (auto& clause : function.clauses) {
            clause.params.push_back(named(kLast));
            clause.result = {};
            fill(clause.body, self, tails);
        }
        function.name = loopName(function.name);
        function.arity++;
    }

    // Has the tails of `e` fill the last cell with what they gave.
    static auto fill(ExprPtr& e, const Key& self, const Tails& tails) -> void {
        if (tails.grows(*e)) {
            auto& grown = std::get<ir::Let>(e->node);
            auto call = std::move(grown.value);
            auto list = std::move(std::get<ir::MakeList>(grown.body->node));
            // The last of its elements gets a cell of its own, to be filled next.
            std::vector<ExprPtr> last;
            last.push_back(std::move(list.elements.back()));
            list.elements.pop_back();
            goOn(std::get<Call>(call->node), ir::var(kNext));
            auto filled = fillRest(ir::var(list.elements.empty() ? kNext : kRest));
            if (!list.elements.empty()) {
                filled = backend::let(
                    kRest, expr(ir::MakeList{std::move(list.elements), ir::var(kNext)}),
                    std::move(filled));
            }
            e = backend::let(
                kNext, expr(ir::MakeList{std::move(last), std::nullopt}),
                sequence(std::move(filled), std::move(call)));
        } else if (auto* let = std::get_if<ir::Let>(&e->node)) {
            fill(let->body, self, tails);
        } else if (auto* seq = std::get_if<ir::Seq>(&e->node); seq && !seq->exprs.empty()) {
            fill(seq->exprs.back(), self, tails);
        } else if (auto* match = std::get_if<ir::Match>(&e->node)) {
            for (auto& clause : match->clauses) {
                fill(clause.body, self, tails);
            }
        } else if (const auto* call = callOf(*e); call && keyOf(*call) == self) {
            goOn(std::get<Call>(e->node), ir::var(kLast));
        } else {
            if (auto* other = std::get_if<Call>(&e->node)) {
                other->tail = false;
            }
            e = backend::let(kRest, std::move(e), fillRest(ir::var(kRest)));
        }
    }

    // The loop's next round, with the cell it is to fill.
    static auto goOn(Call& call, ExprPtr last) -> void {
        call.name = loopName(call.name);
        call.args.push_back(std::move(last));
        call.arity++;
        call.tail = true;
    }

    std::vector<ir::FunDef>& m_functions;
    std::map<Key, std::set<Key>> m_calls;
};

} // namespace

auto buildListsInLoops(std::vector<ir::FunDef>& functions) -> void {
    ListLoops(functions).run();
}

} // namespace kex::backend
