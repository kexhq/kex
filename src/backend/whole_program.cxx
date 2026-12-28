#include "whole_program.hxx"

#include "../common/well_known.hxx"
#include "../ir/clone.hxx"
#include "../ir/lower.hxx"
#include "../ir/module_passes.hxx"
#include "../ir/walk.hxx"

#include <cctype>
#include <deque>
#include <map>
#include <sstream>

namespace kex::backend {

namespace {

using ir::Call;
using ir::Expr;
using ir::ExprPtr;

auto expr(auto node) -> ExprPtr {
    auto out = std::make_unique<Expr>();
    out->node = std::move(node);
    return out;
}

auto cloneFunction(const ir::FunDef& function) -> ir::FunDef {
    ir::FunDef copy;
    copy.name = function.name;
    copy.arity = function.arity;
    for (const auto& clause : function.clauses) {
        ir::FunClause cloned;
        for (const auto& param : clause.params) {
            cloned.params.push_back(ir::clonePattern(*param));
        }
        if (clause.guard && *clause.guard) {
            cloned.guard = ir::cloneExpr(**clause.guard);
        }
        if (clause.test && *clause.test) {
            cloned.test = ir::cloneExpr(**clause.test);
        }
        cloned.body = ir::cloneExpr(*clause.body);
        copy.clauses.push_back(std::move(cloned));
    }
    return copy;
}

auto atomText(const ExprPtr& e) -> const std::string* {
    const auto* literal = e ? std::get_if<ir::Lit>(&e->node) : nullptr;
    return literal && literal->kind == ir::LitKind::Atom ? &literal->text : nullptr;
}

// The name a runtime call has as an intrinsic: `kex_intrinsic_range:bounds`
// is `range.bounds`, `kex_prelude:showValue` is `prelude.showValue`.
auto intrinsicName(const std::string& module, const std::string& name) -> std::string {
    std::string_view shown = module;
    for (const std::string_view prefix : {"kex_intrinsic_", "kex_", "Kex."}) {
        if (shown.starts_with(prefix)) {
            shown.remove_prefix(prefix.size());
            break;
        }
    }
    return std::string(shown) + "." + name;
}

class Gatherer {
public:
    Gatherer(
        const std::vector<ir::Module>& modules,
        const LibraryFunctions& library,
        const Target& target)
        : m_library(library), m_target(target) {
        for (const auto& module : modules) {
            for (const auto& function : module.functions) {
                m_own[{module.name, function.name, function.arity}] = &function;
            }
        }
    }

    auto run(const std::string& entry) -> WholeProgram {
        WholeProgram program;
        program.main = reach(entry, "main", 0);
        while (!m_pending.empty()) {
            const auto [module, function] = m_pending.front();
            m_pending.pop_front();
            auto copy = cloneFunction(*function);
            copy.name = module + ":" + function->name;
            m_module = module;
            for (auto& clause : copy.clauses) {
                if (clause.test) {
                    unsupported("a clause's test", m_target.name);
                }
                if (clause.guard && *clause.guard) {
                    neutralize(*clause.guard);
                }
                neutralize(clause.body);
            }
            program.functions.push_back(std::move(copy));
        }
        if (!m_missing.empty()) {
            std::string all;
            for (const auto& missing : m_missing) {
                all += (all.empty() ? "" : ", ") + missing;
            }
            unsupported(all, m_target.name);
        }
        return program;
    }

private:
    struct Key {
        std::string module;
        std::string name;
        int arity;
        auto operator<=>(const Key&) const = default;
    };

    // The full name of a function of the program or the library, which is
    // gathered too, or empty.
    auto reach(const std::string& module, const std::string& name, int arity) -> std::string {
        const auto full = module + ":" + name;
        const Key key{module, name, arity};
        if (m_reached.contains(key)) {
            return full;
        }
        const ir::FunDef* function = nullptr;
        if (const auto own = m_own.find(key); own != m_own.end()) {
            function = own->second;
        } else if (const auto* found = m_library(module, name, arity)) {
            function = prepared(module, *found);
        }
        if (!function) {
            return {};
        }
        m_reached.insert(key);
        m_pending.emplace_back(module, function);
        return full;
    }

    // A library function as recorded has had no pass run over it.
    auto prepared(const std::string& module, const ir::FunDef& function) -> const ir::FunDef* {
        auto& alone = m_prepared.emplace_back();
        alone.name = module;
        alone.functions.push_back(cloneFunction(function));
        ir::ModuleAnalysisManager analyses;
        ir::ClauseTestsPass().run(alone, analyses);
        return &alone.functions.front();
    }

    auto has(const std::string& intrinsic, int arity) const -> bool {
        return m_target.intrinsics.contains(intrinsic + "/" + std::to_string(arity));
    }

    auto intrinsic(const std::string& name, std::vector<ExprPtr> args, const std::string& site)
        -> ExprPtr {
        const auto arity = static_cast<int>(args.size());
        if (!has(name, arity)) {
            // Reported together, by `run`.
            m_missing.insert(
                "`" + name + "/" + std::to_string(arity) + "`" +
                (site.empty() ? "" : " (" + site + ")"));
        }
        Call call;
        call.module = kIntrinsic;
        call.name = name;
        call.arity = arity;
        call.args = std::move(args);
        return expr(std::move(call));
    }

    // A call of `module:name`, wherever its code is: the program's own,
    // what the runtime defines for itself, else the library's IR; else the runtime's intrinsics lack it.
    auto resolved(
        const std::string& module,
        const std::string& name,
        std::vector<ExprPtr> args,
        bool tail,
        const std::string& site) -> ExprPtr {
        const auto arity = static_cast<int>(args.size());
        const auto shown = intrinsicName(module, name);
        // The program's own first: its file may be called `range.kex`.
        if (m_own.contains({module, name, arity}) || !has(shown, arity)) {
            if (auto full = reach(module, name, arity); !full.empty()) {
                return expr(Call{"", std::move(full), arity, std::move(args), tail});
            }
        }
        return intrinsic(shown, std::move(args), site);
    }

    auto neutralize(ExprPtr& e) -> void {
        if (!e) {
            return;
        }
        ir::forEachChild(*e, [&](ExprPtr& child) { neutralize(child); });
        auto* call = std::get_if<Call>(&e->node);
        if (!call) {
            return;
        }
        // The summary of a spec's results: there are none, since every other
        // part of a spec is refused.
        if (call->module == "kex_test" && call->name == "maybe_print_summary") {
            e = ir::litUnit();
            return;
        }
        if (call->module == names::kErlangBifModule) {
            e = operation(std::move(*call));
            return;
        }
        const auto module = call->module.empty() ? m_module : call->module;
        e = resolved(module, call->name, std::move(call->args), call->tail, call->faultSite);
    }

    // What an Erlang function lowering chose means.
    auto operation(Call call) -> ExprPtr {
        const auto arity = call.args.size();
        using ir::Op;
        static const std::map<std::pair<std::string, std::size_t>, Op> ops = {
            {{"+", 2}, Op::Add},   {{"-", 2}, Op::Sub},    {{"*", 2}, Op::Mul},
            {{"-", 1}, Op::Neg},   {{"div", 2}, Op::Quot}, {{"rem", 2}, Op::Mod},
            {{"not", 1}, Op::Not}, {{"and", 2}, Op::And},  {{"or", 2}, Op::Or},
        };
        auto op = [&]() -> std::optional<Op> {
            if (const auto found = ops.find({call.name, arity}); found != ops.end()) {
                return found->second;
            }
            return arity == 2 ? ir::comparisonOp(call.name) : std::nullopt;
        }();
        if (op) {
            return expr(ir::Intrinsic{*op, std::move(call.args), {}});
        }
        // Equal as numbers, whatever their types: `1 == 1.0`.
        if ((call.name == "==" || call.name == "/=") && arity == 2) {
            auto equal = intrinsic("number.equal", std::move(call.args), call.faultSite);
            if (call.name == "==") {
                return equal;
            }
            ir::Intrinsic negated{Op::Not, {}, {}};
            negated.args.push_back(std::move(equal));
            return expr(std::move(negated));
        }
        if (call.name == "integer_to_binary" && arity == 1) {
            return intrinsic("integer.text", std::move(call.args), call.faultSite);
        }
        // The message of a failure, put together of its parts.
        if (call.name == "iolist_to_binary" && arity == 1) {
            if (auto* parts = std::get_if<ir::MakeList>(&call.args[0]->node);
                parts && !parts->rest) {
                return expr(ir::Intrinsic{Op::Join, std::move(parts->elements), {}});
            }
        }
        if (call.name == "make_fun" && arity == 3) {
            const auto* module = atomText(call.args[0]);
            const auto* name = atomText(call.args[1]);
            const auto* count = std::get_if<ir::Lit>(&call.args[2]->node);
            if (module && name && count && count->kind == ir::LitKind::Int) {
                return reference(*module, *name, std::stoi(count->text), call.faultSite);
            }
        }
        if (call.name == "element" && arity == 2) {
            if (const auto* at = std::get_if<ir::Lit>(&call.args[0]->node);
                at && at->kind == ir::LitKind::Int) {
                return expr(ir::FieldGet{std::move(call.args[1]), std::stoi(at->text), {}});
            }
        }
        // `is_integer` is `type.integer`.
        if (ir::isTypeTest(call.name) && arity == 1) {
            return intrinsic("type." + call.name.substr(3), std::move(call.args), call.faultSite);
        }
        return intrinsic("value." + call.name, std::move(call.args), call.faultSite);
    }

    // A named function as a value.
    auto reference(
        const std::string& module, const std::string& name, int arity, const std::string& site)
        -> ExprPtr {
        ir::Lambda lambda;
        std::vector<ExprPtr> args;
        for (int i = 0; i < arity; i++) {
            lambda.params.push_back("arg" + std::to_string(i));
            args.push_back(ir::var(lambda.params.back()));
        }
        lambda.body = resolved(module, name, std::move(args), true, site);
        lambda.ownReturnScope = true;
        return expr(std::move(lambda));
    }

    const LibraryFunctions& m_library;
    const Target& m_target;
    std::map<Key, const ir::FunDef*> m_own;
    std::set<Key> m_reached;
    std::set<std::string> m_missing;
    std::deque<std::pair<std::string, const ir::FunDef*>> m_pending;
    std::deque<ir::Module> m_prepared;
    std::string m_module;
};

} // namespace

auto intrinsicsIn(std::string_view runtimeSource) -> std::set<std::string> {
    constexpr std::string_view marker = "// intrinsic ";
    std::set<std::string> found;
    std::istringstream lines{std::string(runtimeSource)};
    for (std::string line; std::getline(lines, line);) {
        if (line.starts_with(marker)) {
            found.insert(line.substr(marker.size()));
        }
    }
    return found;
}

auto intrinsicIdentifier(const std::string& name) -> std::string {
    std::string out;
    for (const char c : name) {
        out += std::isalnum(static_cast<unsigned char>(c)) ? c : '_';
    }
    return out;
}

auto unsupported(const std::string& what, const std::string& target) -> void {
    throw ir::LowerError(diag::Code::UnsupportedByBackend, {{"what", what}, {"backend", target}});
}

auto gather(
    const std::vector<ir::Module>& modules, const LibraryFunctions& library, const Target& target)
    -> WholeProgram {
    if (modules.empty() || !modules.front().hasMain) {
        unsupported("a program without `main`", target.name);
    }
    if (modules.front().mainArity != 0) {
        unsupported("a `main` that takes arguments", target.name);
    }
    return Gatherer(modules, library, target).run(modules.front().name);
}

} // namespace kex::backend
