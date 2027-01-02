#include "emit_core.hxx"
#include "primitives.hxx"
#include "module_passes.hxx"
#include "../pass/options.hxx"
#include "walk.hxx"
#include "erlang_operations.hxx"
#include "lower.hxx"
#include "../common/stack_guard.hxx"
#include "../common/utf8.hxx"
#include <algorithm>
#include <cctype>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <tuple>
#include <utility>

namespace kex::ir {

namespace {

// Kex name / IR fresh name → Core Erlang variable. Fresh names already start
// with '_' (valid); Kex names get their first letter uppercased.
//
// A Kex identifier may also end in `?` or `!` (`required?`, `save!`), neither
// of which Core Erlang accepts in a variable — emitted raw, a parameter named
// `required?` made erlc reject the whole module with a syntax error
// (examples/options.kex). Escape any such character as `@` plus its hex code:
// `@` cannot appear in a Kex identifier, so the encoding cannot collide with
// an ordinary name.
auto erlVar(const std::string& s) -> std::string {
    if (s.empty()) {
        return "_V";
    }
    static const char* kHex = "0123456789ABCDEF";
    auto append = [&](std::string& out, unsigned char c) {
        if (std::isalnum(c) || c == '_' || c == '@') {
            out += static_cast<char>(c);
            return;
        }
        out += '@';
        out += kHex[c >> 4];
        out += kHex[c & 0x0F];
    };
    std::string out;
    // A fresh IR name already starts with '_', which Core Erlang accepts —
    // but it CARRIES the Kex name it was derived from (`_ir_open?0`), so the
    // rest still needs escaping. Returning early here let a `var open?` reach
    // erlc verbatim and take the whole module down with a syntax error.
    // A name starting outside ASCII (`名前`) has no letter to uppercase:
    // its raw lead byte is a Latin-1 character to erlc, an uppercase one
    // for `á` (0xC3, `Ã`) by luck and a lowercase one for `名` (0xE5, `å`),
    // which no variable may start with. It takes `V@@` and escapes the
    // byte instead; `@@` is never produced otherwise, so the name cannot
    // meet another.
    const auto lead = static_cast<unsigned char>(s[0]);
    size_t from = 1;
    if (lead == '_') {
        out += '_';
    } else if (lead < 0x80 && std::isalpha(lead)) {
        out += static_cast<char>(std::toupper(lead));
    } else {
        out += "V@@";
        from = 0;
    }
    for (size_t i = from; i < s.size(); i++) {
        append(out, static_cast<unsigned char>(s[i]));
    }
    return out;
}

// A Kex String is a UTF-8 binary on BEAM (charlists are ambiguous with
// integer lists). Emit one 8-bit segment per byte — the source text is
// already UTF-8, so no re-encoding is needed, and byte segments work
// identically in expression and pattern position.
auto erlBinary(const std::string& s) -> std::string {
    std::string out = "#{";
    bool first = true;
    for (unsigned char c : s) {
        if (!first) {
            out += ",";
        }
        first = false;
        out += "#<" + std::to_string(static_cast<int>(c)) + ">(8,1,'integer',['unsigned'|['big']])";
    }
    return out + "}#";
}

// `s`'s bytes as a Core Erlang string literal: a list of those bytes, written
// in a few characters each where erlBinary spends some fifty per byte. For a
// constant only the runtime reads, which turns it back into the bytes with
// list_to_binary/1 — not for a Kex String, which is a binary.
auto erlByteString(const std::string& s) -> std::string {
    std::string out = "\"";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += static_cast<char>(c);
        } else if (c >= 0x20 && c < 0x7f) {
            out += static_cast<char>(c);
        } else {
            out += '\\';
            out += static_cast<char>('0' + ((c >> 6) & 7));
            out += static_cast<char>('0' + ((c >> 3) & 7));
            out += static_cast<char>('0' + (c & 7));
        }
    }
    return out + "\"";
}

// Whether `e`'s value can be the variable `name` itself, so that a call bound
// to `name` would be what `e` returns. Errs towards yes: erlc folds
// `let <X> = call in X`, through copies and single-clause cases, into a tail
// call, whose caller's frame is gone from a stack trace.
auto mayReturnVar(const ExprPtr& e, const std::string& name) -> bool {
    if (!e) {
        return false;
    }
    return std::visit(
        [&](const auto& n) -> bool {
            using T = std::decay_t<decltype(n)>;
            if constexpr (std::is_same_v<T, Var>) {
                return n.name == name;
            } else if constexpr (std::is_same_v<T, Let>) {
                return mayReturnVar(n.body, name) ||
                       (mayReturnVar(n.value, name) && mayReturnVar(n.body, n.name));
            } else if constexpr (std::is_same_v<T, Seq>) {
                return !n.exprs.empty() && mayReturnVar(n.exprs.back(), name);
            } else if constexpr (std::is_same_v<T, Match>) {
                for (const auto& clause : n.clauses) {
                    if (mayReturnVar(clause.body, name)) {
                        return true;
                    }
                    for (size_t i = 0; i < n.subjects.size() && i < clause.patterns.size(); i++) {
                        const auto& p = *clause.patterns[i];
                        if (!mayReturnVar(n.subjects[i], name)) {
                            continue;
                        }
                        if ((p.kind == PatKind::Var && mayReturnVar(clause.body, p.name)) ||
                            (!p.alias.empty() && mayReturnVar(clause.body, p.alias))) {
                            return true;
                        }
                    }
                }
                return false;
            } else if constexpr (std::is_same_v<T, LetRec>) {
                return mayReturnVar(n.contBody, name);
            } else if constexpr (std::is_same_v<T, TryCatch>) {
                return mayReturnVar(n.body, name) ||
                       std::any_of(n.clauses.begin(), n.clauses.end(), [&](const auto& c) {
                           return mayReturnVar(c.body, name);
                       });
            } else if constexpr (std::is_same_v<T, Receive>) {
                return std::any_of(
                           n.clauses.begin(), n.clauses.end(),
                           [&](const auto& c) { return mayReturnVar(c.body, name); }) ||
                       (n.afterBody && mayReturnVar(*n.afterBody, name));
            } else {
                return false;
            }
        },
        e->node);
}

// Collects into `out` the calls in `e` whose result the code goes on to use
// (`consumed`): such a call is never a tail call, so its caller's frame, and
// the line it carries, is on the stack while the callee runs. A function's or
// a block's body starts as possibly tail. Everything else errs towards
// possibly tail, which keeps a call's try (Emitter::locatedCall).
auto collectConsumed(const ExprPtr& e, bool consumed, std::set<const void*>& out) -> void {
    if (!e) {
        return;
    }
    std::visit(
        [&](const auto& n) {
            using T = std::decay_t<decltype(n)>;
            if constexpr (std::is_same_v<T, Call> || std::is_same_v<T, CallIndirect>) {
                if (consumed) {
                    out.insert(&n);
                }
                // Arguments are mostly atomic, but not always: a spread is
                // `lists:append` over the lists' own lets.
                forEachChild(*e, [&](const ExprPtr& child) { collectConsumed(child, true, out); });
            } else if constexpr (std::is_same_v<T, Let>) {
                collectConsumed(n.value, consumed || !mayReturnVar(n.body, n.name), out);
                collectConsumed(n.body, consumed, out);
            } else if constexpr (std::is_same_v<T, Seq>) {
                for (size_t i = 0; i < n.exprs.size(); i++) {
                    collectConsumed(n.exprs[i], consumed || i + 1 < n.exprs.size(), out);
                }
            } else if constexpr (std::is_same_v<T, Match>) {
                for (size_t i = 0; i < n.subjects.size(); i++) {
                    bool returned = false;
                    for (const auto& clause : n.clauses) {
                        if (i < clause.patterns.size()) {
                            const auto& p = *clause.patterns[i];
                            returned =
                                returned ||
                                (p.kind == PatKind::Var && mayReturnVar(clause.body, p.name)) ||
                                (!p.alias.empty() && mayReturnVar(clause.body, p.alias));
                        }
                    }
                    collectConsumed(n.subjects[i], consumed || !returned, out);
                }
                for (const auto& clause : n.clauses) {
                    if (clause.guard) {
                        collectConsumed(*clause.guard, true, out);
                    }
                    collectConsumed(clause.body, consumed, out);
                }
            } else if constexpr (std::is_same_v<T, TryCatch>) {
                collectConsumed(n.body, true, out);
                for (const auto& clause : n.clauses) {
                    if (clause.guard) {
                        collectConsumed(*clause.guard, true, out);
                    }
                    collectConsumed(clause.body, consumed, out);
                }
            } else if constexpr (std::is_same_v<T, Lambda>) {
                collectConsumed(n.body, false, out);
            } else if constexpr (std::is_same_v<T, LetRec>) {
                collectConsumed(n.funBody, false, out);
                collectConsumed(n.contBody, consumed, out);
            } else if constexpr (std::is_same_v<T, Receive>) {
                for (const auto& clause : n.clauses) {
                    collectConsumed(clause.body, consumed, out);
                }
                if (n.timeout) {
                    collectConsumed(*n.timeout, true, out);
                }
                if (n.afterBody) {
                    collectConsumed(*n.afterBody, consumed, out);
                }
            } else {
                forEachChild(*e, [&](const ExprPtr& child) { collectConsumed(child, true, out); });
            }
        },
        e->node);
}

// The pairs of a map made of a list whose keys are distinct literals, as a
// map literal lowers: Core writes those as its own map, which erlc folds into
// one literal when the values are constant too. Null for any other call.
auto literalKeyedPairs(const Call& c) -> const MakeList* {
    if (c.module != primitives::kMapModule || c.name != primitives::kFrom || c.args.size() != 1) {
        return nullptr;
    }
    const auto* list = std::get_if<MakeList>(&c.args[0]->node);
    if (!list || list->rest || list->elements.empty()) {
        return nullptr;
    }
    std::set<std::pair<LitKind, std::string>> keys;
    for (const auto& element : list->elements) {
        const auto* pair = std::get_if<MakeTuple>(&element->node);
        const auto* key = pair && pair->elements.size() == 2
                              ? std::get_if<Lit>(&pair->elements[0]->node)
                              : nullptr;
        if (!key || !keys.insert({key->kind, key->text}).second) {
            return nullptr;
        }
    }
    return list;
}

// Does `e` do work beyond building data and arithmetic: a call, or a loop?
auto doesWork(const Expr& e) -> bool {
    const auto* call = std::get_if<Call>(&e.node);
    if ((call && !literalKeyedPairs(*call)) || std::holds_alternative<CallIndirect>(e.node) ||
        std::holds_alternative<LetRec>(e.node)) {
        return true;
    }
    bool found = false;
    forEachChild(e, [&](const ExprPtr& child) { found = found || doesWork(*child); });
    return found;
}

// Does `e` leave or wait other than by answering a value: a `return`, a
// failed `.try`, a catch around them, or a receive? Such a body is not wrapped
// in another expression.
auto leavesOrWaits(const Expr& e) -> bool {
    if (std::holds_alternative<Return>(e.node) || std::holds_alternative<TryThrow>(e.node) ||
        std::holds_alternative<TryCatch>(e.node) || std::holds_alternative<Receive>(e.node)) {
        return true;
    }
    bool found = false;
    forEachChild(e, [&](const ExprPtr& child) { found = found || leavesOrWaits(*child); });
    return found;
}

// FNV-1a, as hex: the same text gives the same digest in every build.
auto digest(const std::string& text) -> std::string {
    std::uint64_t hash = 14695981039346656037ULL;
    for (const unsigned char c : text) {
        hash = (hash ^ c) * 1099511628211ULL;
    }
    std::ostringstream out;
    out << std::hex << hash;
    return out.str();
}

struct Emitter {
    int wildCounter = 0;
    // The module being emitted, and the function the BEAM runs when it loads
    // it: a constant's cached value is filed under the module.
    std::string m_moduleName;
    bool m_returnThrows = false;
    // The Core variable holding the running function's return tag, when a
    // block inside it contains a `return`; empty otherwise.
    std::string m_returnTag;
    // Emitting a block body whose `return` targets m_returnTag.
    bool m_inBlock = false;

    // Does this IR subtree contain a Return node? A Lambda is not entered
    // unless `throughLambdas`: its returns are handled by the lambda itself
    // (see the Lambda case in emit), while the function it sits in only needs
    // to know that one exists — see hasBlockReturn.
    static auto hasReturn(const ExprPtr& e, bool throughLambdas = false) -> bool {
        if (!e) {
            return false;
        }
        if (std::holds_alternative<Return>(e->node)) {
            return true;
        }
        // A named local function's returns are its own.
        if (const auto* lambda = std::get_if<Lambda>(&e->node)) {
            return throughLambdas && !lambda->ownReturnScope &&
                   hasReturn(lambda->body, throughLambdas);
        }
        // Everything else — loops and guard continuations included: they
        // lower to a LetRec but stay in the SAME return scope, so a `return`
        // inside a loop escapes the enclosing function.
        return anyChild(*e, [&](const ExprPtr& child) { return hasReturn(child, throughLambdas); });
    }

    // Does a block (Lambda) somewhere under this body contain a `return`? Such
    // a return leaves the function the block was WRITTEN in, Ruby-style, so
    // that function needs a return tag the block can name (kexhq/kex#408).
    static auto hasBlockReturn(const ExprPtr& e) -> bool {
        if (!e) {
            return false;
        }
        if (const auto* lambda = std::get_if<Lambda>(&e->node)) {
            return !lambda->ownReturnScope && hasReturn(lambda->body, /*throughLambdas=*/true);
        }
        return anyChild(*e, [](const ExprPtr& child) { return hasBlockReturn(child); });
    }

    // Wrap a body so a thrown {'kex_return', V} becomes the value; anything
    // else is re-raised. Structure mirrors what erlc emits for try/catch.
    auto uniq(const char* p) -> std::string {
        return std::string(p) + std::to_string(wildCounter++);
    }
    auto wrapReturnCatch(const std::string& body) -> std::string {
        std::string rv = uniq("_Ret"), rvv = uniq("_RV");
        std::string cls = uniq("_Cls"), rsn = uniq("_Rsn"), trc = uniq("_Trc");
        std::string t = uniq("_T"), c = uniq("_C"), r = uniq("_R"), tr = uniq("_Tr");
        return "try\n    " + body +
               "\n"
               "of <" +
               rv + "> -> " + rv +
               "\n"
               "catch <" +
               cls + ", " + rsn + ", " + trc +
               "> ->\n"
               "  case <" +
               cls + ", " + rsn + ", " + trc +
               "> of\n"
               "    <'throw', {'kex_return', " +
               rvv + "}, " + t + "> when 'true' -> " + rvv +
               "\n"
               "    <" +
               c + ", " + r + ", " + tr + "> when 'true' -> primop 'raise'(" + trc + ", " + rsn +
               ")\n"
               "  end";
    }
    // A call the program wrote into library code (Call::faultSite): a fault
    // from there that names no place, an `error` whose reason is a String, is
    // raised again naming `site` (kex_intrinsic_fun:located), with its stack
    // trace. Every other exception passes on untouched. A call that does not
    // fail pays for the try and nothing more.
    //
    // Only a call that may be a tail call is written this way: one whose
    // result is used carries its site as its line instead (atSite), with no
    // try, and the fault is placed where it is caught.
    //
    // There is one such call for nearly every call a program makes, so the
    // try lives out of line: a remote or function-value call goes through
    // one of the module's located helpers (locatedHelpers), and only a local
    // call, which a helper cannot reach, has it inline. Hundreds of inline
    // trys in a module doubled erlc's time on it.
    //
    // A remote call has a helper of its own target, one per module, function
    // and arity, calling it by name. One per arity taking the module and
    // function as arguments made every such call a dynamic apply: a third of
    // the time of a loop interpolating two strings (#1078).
    // The site is a string literal, not a binary: as erlBinary segments it
    // cost kilobytes of Core text at every call.
    // `call` in that try, `site` the Core expression naming its place.
    // `body` in a try that handles one kind of exception: `pattern` over
    // <Class, Reason> where `guard` holds, answered by `handler`, which is
    // given the stack trace's variable. Anything else is raised again with
    // its own trace.
    auto tryHandling(
        const std::string& body,
        const std::string& pattern,
        const std::string& guard,
        const std::function<std::string(const std::string&)>& handler) -> std::string {
        const auto value = uniq("_Val"), cls = uniq("_Cls"), rsn = uniq("_Rsn"), trc = uniq("_Trc"),
                   c = uniq("_C"), r = uniq("_R");
        return "try\n    " + body + "\nof <" + value + "> -> " + value + "\ncatch <" + cls + ", " +
               rsn + ", " + trc + "> ->\n  case <" + cls + ", " + rsn + "> of\n    <" + pattern +
               "> when " + guard + " ->\n      " + handler(trc) + "\n    <" + c + ", " + r +
               "> when 'true' -> primop 'raise'(" + trc + ", " + rsn + ")\n  end";
    }
    auto locatedTry(const std::string& call, const std::string& site) -> std::string {
        const auto fault = uniq("_F");
        return tryHandling(
            call, "'error', " + fault, "call 'erlang':'is_binary'(" + fault + ")",
            [&](const std::string& trace) {
                return "primop 'raise'(" + trace + ", call 'kex_intrinsic_fun':'located'(" + fault +
                       ", " + site + ", primop 'build_stacktrace'(" + trace + ")))";
            });
    }
    auto locatedCall(const std::string& call, const std::string& site) -> std::string {
        return locatedTry(call, erlByteString(site));
    }
    // The calls whose result the code goes on to use (collectConsumed). One
    // of them that leads into library code needs no try: the call carries
    // its site as its line, the caller's frame keeps that line on the stack
    // while the callee runs, and whoever catches a fault reads it off the
    // stack trace (kex_intrinsic_fun:placed). A call that may be a tail call
    // leaves no frame, so it keeps its try. A call of a function value never has
    // one: the function places its own faults (Lowering::locateCapture), and a
    // try would keep a frame for every such call in a chain of them.
    std::set<const void*> m_consumed;
    // The module's sites, numbered from 1 by the line each call carries,
    // which '__kexSites'/0 turns back into `file:line:col`.
    std::vector<std::string> m_sites;
    std::map<std::string, size_t> m_siteLines;
    auto siteLine(const std::string& site) -> size_t {
        auto [it, added] = m_siteLines.try_emplace(site, m_sites.size() + 1);
        if (added) {
            m_sites.push_back(site);
        }
        return it->second;
    }
    // `call`, carrying `site` as its line. BEAM keeps a line only with a
    // file, so the site's own file goes with it.
    auto atSite(const std::string& call, const std::string& site) -> std::string {
        auto file = site;
        for (int i = 0; i < 2; i++) {
            if (const auto colon = file.rfind(':'); colon != std::string::npos) {
                file.resize(colon);
            }
        }
        return "( " + call + " -| [" + std::to_string(siteLine(site)) + ", {'file', " +
               erlByteString(file) + "}] )";
    }
    auto sitesFunction() const -> std::string {
        std::string out = "'__kexSites'/0 =\n  fun () ->\n    {";
        for (size_t i = 0; i < m_sites.size(); i++) {
            out += (i ? ", " : "") + erlByteString(m_sites[i]);
        }
        return out + "}\n";
    }
    // The targets of the remote calls (module, function, arity), each
    // numbering its helper.
    std::map<std::tuple<std::string, std::string, size_t>, size_t> m_locatedRemote;
    static auto locatedRemoteName(size_t helper, size_t arity) -> std::string {
        return "'__kexLocated" + std::to_string(helper) + "'/" + std::to_string(arity + 1);
    }
    static auto helperParams(size_t arity) -> std::string {
        std::string params;
        for (size_t i = 0; i < arity; i++) {
            params += (i ? ", _A" : "_A") + std::to_string(i);
        }
        return params;
    }
    // `'__kexLocatedN'(Args..., Site)` calls its target with Args..., placing a
    // fault at Site (locatedCall).
    auto locatedHelpers() -> std::string {
        std::string out;
        for (const auto& [target, helper] : m_locatedRemote) {
            const auto& [module, name, arity] = target;
            const auto params = helperParams(arity);
            out += locatedRemoteName(helper, arity) + " =\n  fun (" +
                   (params.empty() ? "" : params + ", ") + "_Site) ->\n    " +
                   locatedTry("call '" + module + "':'" + name + "'(" + params + ")", "_Site") +
                   "\n";
        }
        return out;
    }
    auto locatedRemoteCall(const Call& c) -> std::string {
        const auto arity = c.args.size();
        const auto [module, name] = erlangFunction(c);
        const auto helper =
            m_locatedRemote.try_emplace({module, name, arity}, m_locatedRemote.size())
                .first->second;
        std::string out = "apply " + locatedRemoteName(helper, arity) + "(";
        for (const auto& arg : c.args) {
            out += emit(arg) + ", ";
        }
        return out + erlByteString(c.faultSite) + ")";
    }
    // Emit a clause body, wrapping it in the return try/catch iff it contains
    // an early return.
    auto emitClauseBody(const ExprPtr& body) -> std::string {
        const bool blockReturn = hasBlockReturn(body);
        if (!hasReturn(body) && !blockReturn) {
            const bool savedBlock = m_inBlock;
            m_inBlock = false;
            auto plain = emit(body);
            m_inBlock = savedBlock;
            return plain;
        }
        const bool saved = m_returnThrows;
        const bool savedBlock = m_inBlock;
        const auto savedTag = m_returnTag;
        m_returnThrows = true;
        m_inBlock = false;
        if (blockReturn) {
            m_returnTag = uniq("_RetTag");
        }
        std::string b = blockReturn ? wrapTaggedReturnCatch(emit(body), m_returnTag)
                                    : wrapReturnCatch(emit(body));
        m_returnThrows = saved;
        m_inBlock = savedBlock;
        m_returnTag = savedTag;
        return b;
    }

    // A function a block can return from. The tag is a fresh reference per
    // call, so a block names the invocation it was written in, not whichever
    // function happens to be nearest on the stack (a HOF written in Kex with
    // an early return of its own must not swallow it). It is marked live in
    // the process dictionary while the call runs: a block called after its
    // function returned (a stored route handler) finds it gone and returns
    // from itself instead of throwing into an unrelated caller.
    auto wrapTaggedReturnCatch(const std::string& body, const std::string& tag) -> std::string {
        std::string rv = uniq("_Ret"), rvv = uniq("_RV"), rvt = uniq("_RV");
        std::string cls = uniq("_Cls"), rsn = uniq("_Rsn"), trc = uniq("_Trc");
        std::string t = uniq("_T"), t2 = uniq("_T"), got = uniq("_Tg");
        std::string c = uniq("_C"), r = uniq("_R"), tr = uniq("_Tr");
        const std::string key = "{'kex_frame', " + tag + "}";
        const std::string erase = "call 'erlang':'erase'(" + key + ")";
        return "let <" + tag +
               "> = call 'erlang':'make_ref'()\n"
               "in do call 'erlang':'put'(" +
               key +
               ", 'true')\n"
               "try\n    " +
               body +
               "\n"
               "of <" +
               rv + "> -> do " + erase + " " + rv +
               "\n"
               "catch <" +
               cls + ", " + rsn + ", " + trc +
               "> ->\n"
               "  do " +
               erase +
               "\n"
               "  case <" +
               cls + ", " + rsn + ", " + trc +
               "> of\n"
               "    <'throw', {'kex_return', " +
               rvv + "}, " + t + "> when 'true' -> " + rvv +
               "\n"
               "    <'throw', {'kex_return', " +
               got + ", " + rvt + "}, " + t2 + "> when call 'erlang':'=:='(" + got + ", " + tag +
               ") -> " + rvt +
               "\n"
               "    <" +
               c + ", " + r + ", " + tr + "> when 'true' -> primop 'raise'(" + trc + ", " + rsn +
               ")\n"
               "  end";
    }

    // A block's own direct returns: rethrown toward the function while its
    // call is still running, the block's value once it is not.
    auto wrapBlockReturnCatch(const std::string& body, const std::string& tag) -> std::string {
        std::string rv = uniq("_Ret"), rvt = uniq("_RV");
        std::string cls = uniq("_Cls"), rsn = uniq("_Rsn"), trc = uniq("_Trc");
        std::string t = uniq("_T"), got = uniq("_Tg");
        std::string c = uniq("_C"), r = uniq("_R"), tr = uniq("_Tr");
        return "try\n    " + body +
               "\n"
               "of <" +
               rv + "> -> " + rv +
               "\n"
               "catch <" +
               cls + ", " + rsn + ", " + trc +
               "> ->\n"
               "  case <" +
               cls + ", " + rsn + ", " + trc +
               "> of\n"
               "    <'throw', {'kex_return', " +
               got + ", " + rvt + "}, " + t + "> when call 'erlang':'=:='(" + got + ", " + tag +
               ") ->\n"
               "      case call 'erlang':'get'({'kex_frame', " +
               tag +
               "}) of\n"
               "        <'true'> when 'true' -> primop 'raise'(" +
               trc + ", " + rsn +
               ")\n"
               "        <" +
               uniq("_Gone") + "> when 'true' -> " + rvt +
               "\n"
               "      end\n"
               "    <" +
               c + ", " + r + ", " + tr + "> when 'true' -> primop 'raise'(" + trc + ", " + rsn +
               ")\n"
               "  end";
    }

    // Core Erlang treats `_` as a real variable, so repeating it within one
    // pattern is a duplicate-variable error — each wildcard needs a distinct
    // fresh name.
    auto freshWild() -> std::string {
        return "_Wc" + std::to_string(wildCounter++);
    }
    auto emitLit(const Lit& l) -> std::string {
        switch (l.kind) {
            case LitKind::Int: return l.text;
            case LitKind::Float: return l.text;
            // A Char is a tagged tuple {'Char', Codepoint} — a bare integer
            // is indistinguishable from Int (display, dispatch, [Char] vs
            // [Int]). Works in both expression and pattern position.
            case LitKind::Char: return "{'Char'," + std::to_string(utf8::codepointOf(l.text)) + "}";
            case LitKind::String: return erlBinary(l.text);
            case LitKind::Bool: return l.boolValue ? "'true'" : "'false'";
            case LitKind::None: return "'None'";
            case LitKind::EmptyMap: return "~{}~";
            case LitKind::Atom: {
                // A quoted Kex atom (`:"it's"`) can hold quote and backslash.
                std::string quoted = "'";
                for (char c : l.text) {
                    if (c == '\'' || c == '\\') {
                        quoted += '\\';
                    }
                    quoted += c;
                }
                return quoted + "'";
            }
        }
        return "'undefined'";
    }

    // How an op that may overflow a Float is emitted. Caught: on its own, the
    // BIF in a try of its own. Bare: inside a run of arithmetic one try
    // covers (emitArithRun), the BIF alone. Checked: that run's handler,
    // which computes it again with the runtime operation, failing with the
    // walker's message at the op that overflowed.
    enum class ArithMode { Caught, Bare, Checked };
    ArithMode arithMode = ArithMode::Caught;
    // The function being emitted's checks (FunDef::arithChecks): Bare and
    // Checked set every op's mode, and no run gets a try of its own.
    ArithChecks m_functionArith = ArithChecks::PerRun;

    // Sets the arithmetic mode for one function, or for a block in it, which
    // keeps its own tries: it may run after the function has answered,
    // outside the caller's try. The previous mode comes back when it ends.
    struct ArithScope {
        ArithScope(Emitter& emitter, ArithChecks checks)
            : m_emitter(emitter), m_mode(emitter.arithMode), m_checks(emitter.m_functionArith) {
            emitter.m_functionArith = checks;
            emitter.arithMode = checks == ArithChecks::Bare      ? ArithMode::Bare
                                : checks == ArithChecks::Checked ? ArithMode::Checked
                                                                 : ArithMode::Caught;
        }
        ~ArithScope() {
            m_emitter.arithMode = m_mode;
            m_emitter.m_functionArith = m_checks;
        }
        ArithScope(const ArithScope&) = delete;
        auto operator=(const ArithScope&) -> ArithScope& = delete;

    private:
        Emitter& m_emitter;
        ArithMode m_mode;
        ArithChecks m_checks;
    };

    // A numeric `+`, `-`, `*` or Float `/` that may overflow a Float (Intrinsic::
    // overflowSite): the BIF, with its `badarith` turned into the walker's
    // message at the site. Its operands are atomic, so the handler reads them
    // again. Anything else raised passes on untouched.
    auto overflowChecked(const Intrinsic& in, const char* bif, const char* name) -> std::string {
        const auto left = emit(in.args[0]);
        const auto right = emit(in.args[1]);
        if (arithMode == ArithMode::Checked) {
            return "call 'kex_intrinsic_number':'" + std::string(name) + "'(" + left + ", " +
                   right + ", " + erlByteString(in.overflowSite) + ")";
        }
        const bool floats = in.operands == Operands::Float;
        if (floats && m_floatsProven) {
            return "call 'erlang':'" + std::string(bif) + "'(" + left + ", " + right + ")";
        }
        if (floats) {
            return floatTested(in, bif, name, left, right);
        }
        return arithMode == ArithMode::Bare
                   ? "call 'erlang':'" + std::string(bif) + "'(" + left + ", " + right + ")"
                   : caughtBif(in, bif, name, left, right);
    }

    static auto overflows(const Expr& e) -> bool {
        const auto* in = std::get_if<Intrinsic>(&e.node);
        return in && !in->overflowSite.empty() &&
               (in->op == Op::Add || in->op == Op::Sub || in->op == Op::Mul || in->op == Op::Div);
    }
    // What a run may hold: an intrinsic over atomic operands, which only
    // computes, so the handler can compute it again; and a record's field
    // read, which raises no `badarith`, so a run may go on past it
    // (`a.x - b.x`).
    static auto recomputable(const Expr& e) -> bool {
        const auto* in = std::get_if<Intrinsic>(&e.node);
        return (in && !in->raw) || std::holds_alternative<Var>(e.node) ||
               std::holds_alternative<Lit>(e.node) || fieldRead(e);
    }
    static auto fieldRead(const Expr& e) -> bool {
        const auto* get = std::get_if<FieldGet>(&e.node);
        return get && (std::holds_alternative<Var>(get->record->node) ||
                       std::holds_alternative<Lit>(get->record->node));
    }
    static auto floatOp(const Expr& e) -> const Intrinsic* {
        const auto* in = std::get_if<Intrinsic>(&e.node);
        return in && in->operands == Operands::Float && !in->raw &&
                       (in->op == Op::Add || in->op == Op::Sub || in->op == Op::Mul ||
                        in->op == Op::Div)
                   ? in
                   : nullptr;
    }
    struct Binding {
        const std::string* name;
        const ExprPtr* value;
    };
    // The lets the value of a let binds first, in evaluation order, when they
    // bind the lowering's own temporaries: `let x = (let t = a in b) in c` is
    // `let t = a in let x = b in c` when t is no name c could also mean, and
    // the `_ir_` names are unique within a function. Answers what is left.
    static auto hoist(const ExprPtr* value, std::vector<Binding>& out) -> const ExprPtr* {
        while (const auto* let = std::get_if<Let>(&(*value)->node)) {
            if (!let->name.starts_with("_ir_")) {
                break;
            }
            out.push_back({&let->name, hoist(&let->value, out)});
            value = &let->body;
        }
        return value;
    }
    // A chain of lets holding an op that may overflow a Float, as one
    // sequence of bindings: each run of recomputable ones in it shares a
    // single try instead of one per op, which in a loop cost a stack frame on
    // every turn (spectral-norm spent 15% of its time on them). Answers
    // nothing for a chain with no such op, which is emitted as it was.
    auto emitArithChain(const Let& first) -> std::optional<std::string> {
        std::vector<Binding> bindings;
        const ExprPtr* rest = nullptr;
        for (const Let* let = &first; let;) {
            bindings.push_back({&let->name, hoist(&let->value, bindings)});
            rest = &let->body;
            let = std::get_if<Let>(&(*rest)->node);
        }
        if (std::ranges::none_of(bindings, [](const Binding& b) { return overflows(**b.value); }) &&
            !overflows(**rest)) {
            return std::nullopt;
        }
        std::string out;
        for (size_t i = 0; i < bindings.size();) {
            if (!recomputable(**bindings[i].value)) {
                out += "let <" + erlVar(*bindings[i].name) + "> =\n    " +
                       emit(*bindings[i].value) + "\nin\n";
                i++;
                continue;
            }
            auto end = i;
            while (end < bindings.size() && recomputable(**bindings[end].value)) {
                end++;
            }
            const std::span run(
                bindings.begin() + static_cast<std::ptrdiff_t>(i),
                bindings.begin() + static_cast<std::ptrdiff_t>(end));
            const bool last = end == bindings.size() && recomputable(**rest);
            if (std::ranges::none_of(run, [](const Binding& b) { return overflows(**b.value); }) &&
                !(last && overflows(**rest))) {
                for (const auto& b : run) {
                    out += "let <" + erlVar(*b.name) + "> =\n    " + emit(*b.value) + "\nin\n";
                }
            } else if (last) {
                return out + emitArithRun(run, rest);
            } else {
                out += emitArithRun(run, nullptr);
            }
            i = end;
        }
        return out + emit(*rest);
    }
    // What a run without a result ends in: the values of its names, for the
    // let that binds them. One value is written plain: `<X>` means the same,
    // but where nothing reads the name erlc's sys_core_fold evaluates it for
    // effect only, and crashes on a list of values there.
    static auto valuesOf(const std::string& names) -> std::string {
        return names.find(',') == std::string::npos ? names : "<" + names + ">";
    }
    // One run of bindings, and the value it ends in if `result` is given, in
    // one try: its ops bare, and on `badarith` the run again with each op
    // checked, which fails where the walker does. Anything else raised
    // passes on untouched. Without a result it binds the run's names for
    // what follows (`let <A, B> = try ... in`).
    auto emitArithRun(std::span<const Binding> run, const ExprPtr* result) -> std::string {
        std::string names;
        for (const auto& b : run) {
            names += (names.empty() ? "" : ", ") + erlVar(*b.name);
        }
        auto lets = [&](std::span<const Binding> part) {
            std::string text;
            for (const auto& b : part) {
                text += "let <" + erlVar(*b.name) + "> =\n    " + emit(*b.value) + "\nin\n";
            }
            return text;
        };
        auto body = [&](ArithMode mode) {
            const auto saved = arithMode;
            arithMode = mode;
            auto text = lets(run) + (result ? emit(*result) : valuesOf(names));
            arithMode = saved;
            return text;
        };
        // A function whose caller checks (ArithChecks::Bare) or which is the
        // check (Checked): the run as that mode computes it, in no try.
        if (m_functionArith != ArithChecks::PerRun) {
            const auto text =
                m_functionArith == ArithChecks::Bare
                    ? floatsTestedOnce(run, result, names).value_or(body(ArithMode::Bare))
                    : body(ArithMode::Checked);
            return result ? text : "let <" + names + "> =\n    " + text + "\nin\n";
        }
        const auto bare = floatsTestedOnce(run, result, names).value_or(body(ArithMode::Bare));
        const auto checked = body(ArithMode::Checked);
        if (result) {
            return tryHandling(
                bare, "'error', 'badarith'", "'true'", [&](const std::string&) { return checked; });
        }
        std::string values;
        for (size_t k = 0; k < run.size(); k++) {
            values += (k ? ", " : "") + uniq("_Run");
        }
        const auto cls = uniq("_Cls"), rsn = uniq("_Rsn"), trc = uniq("_Trc"), c = uniq("_C"),
                   r = uniq("_R"), raised = uniq("_Raised");
        // Every arm answers as many values as the run binds: the raise never
        // returns, but erlc counts what each arm would.
        std::string reraised;
        for (size_t k = 0; k < run.size(); k++) {
            reraised += (k ? ", " : "") + raised;
        }
        return "let <" + names + "> =\n  try\n    " + bare + "\n  of <" + values + "> -> " +
               valuesOf(values) + "\n  catch <" + cls + ", " + rsn + ", " + trc +
               "> ->\n    case <" + cls + ", " + rsn +
               "> of\n      <'error', 'badarith'> when 'true' ->\n        " + checked +
               "\n      <" + c + ", " + r + "> when 'true' ->\n        let <" + raised +
               "> = primop 'raise'(" + trc + ", " + rsn + ") in " + valuesOf(reraised) +
               "\n    end\nin\n";
    }
    // The run's Float ops computed in float registers from end to end. An
    // `is_float` test on each op's operands (floatTested) makes erlc box
    // every result to test it again at the next op: an allocation per op.
    // Here the values the run reads are tested once, up front, rebound under
    // their own names so erlc knows them floats, and every op is the bare
    // BIF. A value no test answers takes the run's checked ops, as each op's
    // own test did. The run's other bindings that read no op's result (the
    // field reads `a.x - b.x` takes) are bound first, so their values can be
    // tested too. Nothing when the run has no Float op.
    auto
    floatsTestedOnce(std::span<const Binding> run, const ExprPtr* result, const std::string& names)
        -> std::optional<std::string> {
        std::set<std::string> computed;
        for (const auto& b : run) {
            if (floatOp(**b.value)) {
                computed.insert(*b.name);
            }
        }
        if (computed.empty()) {
            return std::nullopt;
        }
        auto reads = [](const Expr& e, const std::set<std::string>& names) {
            bool found = false;
            forEachChild(e, [&](const ExprPtr& c) {
                const auto* v = c ? std::get_if<Var>(&c->node) : nullptr;
                found = found || (v && names.contains(v->name));
            });
            return found;
        };
        // Bindings first that need no op's result; then the rest in order.
        std::vector<Binding> first;
        std::vector<Binding> then;
        std::set<std::string> later = computed;
        for (const auto& b : run) {
            if (!floatOp(**b.value) && !reads(**b.value, later)) {
                first.push_back(b);
            } else {
                then.push_back(b);
                later.insert(*b.name);
            }
        }
        std::vector<std::string> tested;
        auto note = [&](const ExprPtr& operand) {
            const auto* v = std::get_if<Var>(&operand->node);
            if (v && !later.contains(v->name) &&
                std::ranges::find(tested, v->name) == tested.end()) {
                tested.push_back(v->name);
            }
        };
        for (const auto& b : then) {
            if (const auto* in = floatOp(**b.value)) {
                std::ranges::for_each(in->args, note);
            }
        }
        if (result) {
            if (const auto* in = floatOp(**result)) {
                std::ranges::for_each(in->args, note);
            }
        }
        if (tested.empty()) {
            return std::nullopt;
        }
        auto part = [&](ArithMode mode) {
            const auto saved = arithMode;
            arithMode = mode;
            std::string text;
            for (const auto& b : then) {
                text += "let <" + erlVar(*b.name) + "> =\n    " + emit(*b.value) + "\nin\n";
            }
            text += result ? emit(*result) : valuesOf(names);
            arithMode = saved;
            return text;
        };
        std::string head;
        for (const auto& b : first) {
            head += "let <" + erlVar(*b.name) + "> =\n    " + emit(*b.value) + "\nin\n";
        }
        std::string values;
        std::string guard;
        std::string others;
        for (const auto& name : tested) {
            const auto v = erlVar(name);
            values += (values.empty() ? "" : ", ") + v;
            const auto test = "call 'erlang':'is_float'(" + v + ")";
            guard = guard.empty() ? test : "call 'erlang':'and'(" + guard + ", " + test + ")";
            others += (others.empty() ? "" : ", ") + uniq("_Nf");
        }
        m_floatsProven = true;
        const auto proven = part(ArithMode::Bare);
        m_floatsProven = false;
        const auto checked = part(ArithMode::Checked);
        return head + "case <" + values + "> of\n  <" + values + "> when " + guard + " ->\n    " +
               proven + "\n  <" + others + "> when 'true' ->\n    " + checked + "\nend";
    }
    bool m_floatsProven = false;

    auto caughtBif(
        const Intrinsic& in,
        const char* bif,
        const char* name,
        const std::string& left,
        const std::string& right) -> std::string {
        return tryHandling(
            "call 'erlang':'" + std::string(bif) + "'(" + left + ", " + right + ")",
            "'error', 'badarith'", "'true'", [&](const std::string&) {
                return "call 'kex_intrinsic_number':'arith_failed'('" + std::string(name) + "', " +
                       left + ", " + right + ", " + erlByteString(in.overflowSite) + ")";
            });
    }
    // An op on two operands the checker typed Float (Operands::Float): the
    // BIF behind an `is_float` test on both, which tells erlc they are floats
    // where its own inference cannot (the arguments of an exported function),
    // so it computes in float registers instead of leaving the JIT for the
    // generic `+`. Anything else (a program run unchecked) takes the checked
    // runtime operation, which answers as the walker does. The two arms must
    // differ, or erlc merges them and drops the test.
    auto floatTested(
        const Intrinsic& in,
        const char* bif,
        const char* name,
        const std::string& left,
        const std::string& right) -> std::string {
        const auto x = uniq("_Fl"), y = uniq("_Fr"), p = uniq("_Gl"), q = uniq("_Gr");
        const auto op = arithMode == ArithMode::Bare
                            ? "call 'erlang':'" + std::string(bif) + "'(" + x + ", " + y + ")"
                            : caughtBif(in, bif, name, x, y);
        return "case <" + left + ", " + right + "> of\n  <" + x + ", " + y +
               "> when call 'erlang':'and'(call 'erlang':'is_float'(" + x +
               "), call 'erlang':'is_float'(" + y + ")) ->\n    " + op + "\n  <" + p + ", " + q +
               "> when 'true' ->\n    call 'kex_intrinsic_number':'" + std::string(name) + "'(" +
               p + ", " + q + ", " + erlByteString(in.overflowSite) + ")\nend";
    }

    // One binary construction: a literal's bytes in place, every other piece
    // whole, as erlc builds `<<"a", X/binary>>`.
    auto emitJoin(const Intrinsic& in) -> std::string {
        std::string out = "#{";
        bool first = true;
        for (const auto& arg : in.args) {
            std::string segment;
            if (const auto* text = std::get_if<Lit>(&arg->node);
                text && text->kind == LitKind::String) {
                const auto bytes = erlBinary(text->text);
                // Its byte segments, without the literal's #{ }#.
                segment = bytes.substr(2, bytes.size() - 4);
            } else {
                segment = "#<" + emit(arg) + ">('all',8,'binary',['unsigned'|['big']])";
            }
            if (segment.empty()) {
                continue;
            }
            out += (first ? "" : ",") + segment;
            first = false;
        }
        return out + "}#";
    }

    // Integer `/` (Op::Quot): `div` outright when the divisor is a nonzero
    // literal. Otherwise `div` runs inline only for a small-integer dividend
    // and a nonzero divisor; a zero divisor goes to the runtime division,
    // which fails with the walker's message at the site, and so does a big
    // dividend. Inline `div` is about 30% quicker on small integers, but on
    // bignums it made the caller slower than the call it replaced (pidigits
    // 1.07-1.15x), so a big dividend keeps the call.
    auto emitQuot(const Intrinsic& in) -> std::string {
        const auto left = emit(in.args[0]);
        const auto right = emit(in.args[1]);
        if (const auto* divisor = std::get_if<Lit>(&in.args[1]->node);
            divisor && divisor->kind == LitKind::Int && divisor->text != "0") {
            return "call 'erlang':'div'(" + left + ", " + right + ")";
        }
        // The bounds of a small integer on a 64-bit BEAM.
        constexpr const char* smallMin = "-576460752303423488";
        constexpr const char* smallMax = "576460752303423487";
        const auto dividend = freshWild();
        const auto divisor = freshWild();
        const auto operands = "<" + dividend + ", " + divisor + ">";
        return "case <" + left + ", " + right + "> of\n  " + operands +
               " when call 'erlang':'and'(call 'erlang':'=<'(" + smallMin + ", " + dividend +
               "), call 'erlang':'and'(call 'erlang':'=<'(" + dividend + ", " + smallMax +
               "), call 'erlang':'=/='(" + divisor + ", 0))) ->\n    call 'erlang':'div'(" +
               dividend + ", " + divisor + ")\n  " + operands +
               " when 'true' ->\n    call 'kex_intrinsic_number':'divide'(" + dividend + ", " +
               divisor + ", " + erlByteString(in.overflowSite) + ")\nend";
    }

    // `op` as the function of `erlang` it is.
    auto emitOperator(const Intrinsic& in) -> std::string {
        std::string args;
        for (const auto& arg : in.args) {
            args += (args.empty() ? "" : ", ") + emit(arg);
        }
        return "call 'erlang':'" + std::string(erlangOperator(in.op)) + "'(" + args + ")";
    }

    auto emitIntrinsic(const Intrinsic& in) -> std::string {
        auto a = [&](int i) { return emit(in.args[i]); };
        if (in.raw) {
            const auto computed = emitOperator(in);
            return in.faultSite.empty() ? computed : atSite(computed, in.faultSite);
        }
        if (!in.overflowSite.empty()) {
            switch (in.op) {
                case Op::Add: return overflowChecked(in, "+", "add");
                case Op::Sub: return overflowChecked(in, "-", "sub");
                case Op::Mul: return overflowChecked(in, "*", "mul");
                case Op::Div: return overflowChecked(in, "/", "divide");
                default: break;
            }
        }
        switch (in.op) {
            // + is polymorphic (numeric add / string concat) at runtime; the
            // lowerer routes everything but proven-number addition through
            // kex_intrinsic_number:add. Reaching here without an overflow
            // site means both operands are Integers and the raw BIF is exact.
            case Op::Add:
            case Op::Sub:
            case Op::Mul:
            case Op::Mod:
            case Op::Neg:
            case Op::Eq:
            case Op::Neq:
            case Op::SameNumber:
            case Op::OtherNumber:
            case Op::Lt:
            case Op::Gt:
            case Op::Lte:
            case Op::Gte:
            case Op::Both:
            case Op::Either:
            case Op::Not:
            case Op::IsInteger:
            case Op::IsFloat:
            case Op::IsNumber:
            case Op::IsString:
            case Op::IsBool:
            case Op::IsAtom:
            case Op::IsList:
            case Op::IsMap:
            case Op::IsTuple:
            case Op::IsProcess:
            case Op::IsReference:
            case Op::IsFunction:
            case Op::TakesArguments:
            case Op::IsTagged:
            case Op::TupleSize: return emitOperator(in);
            case Op::Div: return "call 'kex_intrinsic_number':'divide'(" + a(0) + ", " + a(1) + ")";
            case Op::Quot: return emitQuot(in);
            case Op::Pow: return "call 'kex_intrinsic_number':'pow'(" + a(0) + ", " + a(1) + ")";
            case Op::Join: return emitJoin(in);
            case Op::And:
                return "case " + a(0) + " of 'true' when 'true' -> " + a(1) +
                       " 'false' when 'true' -> 'false' end";
            case Op::Or:
                return "case " + a(0) + " of 'true' when 'true' -> 'true'" +
                       " 'false' when 'true' -> " + a(1) + " end";
        }
        return "'undefined'";
    }

    // A map literal, written as Core's own map (literalKeyedPairs).
    auto emitLiteralKeyedMap(const Call& c) -> std::optional<std::string> {
        const auto* list = literalKeyedPairs(c);
        if (!list) {
            return std::nullopt;
        }
        std::string pairs;
        for (const auto& element : list->elements) {
            const auto& pair = std::get<MakeTuple>(element->node);
            pairs += (pairs.empty() ? "" : ", ") + emit(pair.elements[0]) + " => " +
                     emit(pair.elements[1]);
        }
        return "~{" + pairs + "}~";
    }

    auto emitCall(const Call& c) -> std::string {
        if (auto map = emitLiteralKeyedMap(c)) {
            return *map;
        }
        std::string args;
        for (size_t i = 0; i < c.args.size(); i++) {
            if (i) {
                args += ", ";
            }
            args += emit(c.args[i]);
        }
        if (c.module.empty()) {
            const auto call =
                "apply '" + c.name + "'/" + std::to_string(c.arity) + "(" + args + ")";
            if (c.checkedTwin.empty()) {
                return call;
            }
            // The callee computes its Float ops bare: a `badarith` out of it
            // runs its checked twin again, which fails with the walker's
            // message (passes/hoist_arith_checks.hxx).
            return tryHandling(call, "'error', 'badarith'", "'true'", [&](const std::string&) {
                return "apply '" + c.checkedTwin + "'/" + std::to_string(c.arity) + "(" + args +
                       ")";
            });
        }
        const auto [module, name] = erlangFunction(c);
        return "call '" + module + "':'" + name + "'(" + args + ")";
    }

    // Numeric literal patterns compare with `==`, not by Core Erlang's exact
    // pattern match, so `safeDiv(_, 0)` catches a 0.0 divisor exactly as it
    // does in the interpreter. Each one emits a fresh variable plus a guard
    // conjunct collected here; the enclosing clause ANDs them onto its own
    // guard. Nested positions (tuples, constructors, lists) work because
    // every path funnels through emitPattern.
    std::vector<std::string> patGuards;

    auto beginPatGuards() -> void {
        patGuards.clear();
        charLets.clear();
    }

    // Combines the collected conjuncts with a clause's own guard, nesting
    // `erlang:and`. Eager evaluation is safe HERE for one narrow reason: every
    // conjunct compares a variable the pattern already bound, so none of them
    // can raise.
    //
    // It is not safe in general, and must not be relied on elsewhere. A
    // raising guard does NOT reliably fail the clause: on OTP < 28 `erlc
    // +from_core` lets the exception escape, which is how the strict
    // `and(is_tuple(V), element(1,V) =:= Ty)` dispatch guard crashed on any
    // String (see typeGuard in lower.cxx). A conjunct that can raise needs a
    // short-circuiting `case`, not this.
    auto takePatGuards(const std::string& own) -> std::string {
        std::string acc;
        for (const auto& g : patGuards) {
            acc = acc.empty() ? g : "call 'erlang':'and'(" + acc + ", " + g + ")";
        }
        patGuards.clear();
        if (acc.empty()) {
            return own.empty() ? "'true'" : own;
        }
        if (own.empty()) {
            return acc;
        }
        return "call 'erlang':'and'(" + acc + ", " + own + ")";
    }

    // What a String pattern's character segments bound (emitStringPattern):
    // each variable with the raw codepoint its segment holds. The clause binds
    // each as a Char around its guard and body (withCharLets), since a Char
    // is the tagged {'Char', Codepoint} and a segment can only hold the
    // codepoint.
    std::vector<std::pair<std::string, std::string>> charLets;

    auto takeCharLets() -> std::vector<std::pair<std::string, std::string>> {
        return std::exchange(charLets, {});
    }

    static auto
    withCharLets(const std::vector<std::pair<std::string, std::string>>& lets, std::string expr)
        -> std::string {
        for (auto let = lets.rbegin(); let != lets.rend(); ++let) {
            expr = "let <" + let->first + "> = {'Char', " + let->second + "} in " + expr;
        }
        return expr;
    }

    // `[c | rest]` taking a String apart, as Erlang's <<C/utf8, Rest/binary>>.
    auto emitStringPattern(const Pattern& p) -> std::string {
        static const std::string utf8 = "('undefined','undefined','utf8',['unsigned'|['big']])";
        std::vector<std::string> segments;
        for (const auto& element : p.args) {
            std::string value;
            if (element->kind == PatKind::Lit) {
                value = std::to_string(utf8::codepointOf(element->litText));
            } else {
                value = uniq("_Cp");
                if (element->kind == PatKind::Var) {
                    charLets.push_back({erlVar(element->name), value});
                }
            }
            segments.push_back("#<" + value + ">" + utf8);
        }
        if (p.rest) {
            if (p.rest->kind == PatKind::Lit) {
                const auto bytes = erlBinary(p.rest->litText);
                // The literal's own byte segments, without its #{ }#.
                if (bytes.size() > 4) {
                    segments.push_back(bytes.substr(2, bytes.size() - 4));
                }
            } else {
                const auto tail = p.rest->kind == PatKind::Var ? erlVar(p.rest->name) : freshWild();
                segments.push_back("#<" + tail + ">('all',8,'binary',['unsigned'|['big']])");
            }
        }
        std::string out = "#{";
        for (std::size_t i = 0; i < segments.size(); ++i) {
            out += (i ? "," : "") + segments[i];
        }
        return out + "}#";
    }

    // `[byte | rest]` taking a Binary's storage apart, as Erlang's
    // <<Byte, Rest/binary>>, and `[]` as its <<>>.
    auto emitBytesPattern(const Pattern& p) -> std::string {
        std::string out = "#{";
        for (const auto& byte : p.args) {
            out += "#<" + emitPattern(*byte) + ">(8,1,'integer',['unsigned'|['big']]),";
        }
        if (p.rest) {
            return out + "#<" + emitPattern(*p.rest) + ">('all',8,'binary',['unsigned'|['big']])}#";
        }
        if (!p.args.empty()) {
            out.pop_back();
        }
        return out + "}#";
    }

    auto emitPattern(const Pattern& p) -> std::string {
        if (kex::stack::nearEnd()) {
            throw LowerError(diag::Code::NestedTooDeepToCompile);
        }
        // `This = {'B', N}`: the whole value bound beside its parts.
        if (!p.alias.empty()) {
            return erlVar(p.alias) + " = " + emitPatternShape(p);
        }
        return emitPatternShape(p);
    }

    auto emitPatternShape(const Pattern& p) -> std::string {
        switch (p.kind) {
            case PatKind::Wild: return freshWild();
            case PatKind::Var: return erlVar(p.name);
            case PatKind::Lit: {
                Lit l;
                l.kind = p.litKind;
                l.text = p.litText;
                l.boolValue = p.litBool;
                if (p.litKind == LitKind::Int || p.litKind == LitKind::Float) {
                    std::string v = "_Nc" + std::to_string(wildCounter++);
                    patGuards.push_back("call 'erlang':'=='(" + v + ", " + emitLit(l) + ")");
                    return v;
                }
                return emitLit(l);
            }
            case PatKind::Construct: {
                if (p.args.empty()) {
                    return "'" + p.tag + "'";
                }
                std::string s = "{'" + p.tag + "'";
                for (const auto& a : p.args) {
                    s += ", " + emitPattern(*a);
                }
                return s + "}";
            }
            case PatKind::Tuple: {
                std::string s = "{";
                for (size_t i = 0; i < p.args.size(); i++) {
                    if (i) {
                        s += ", ";
                    }
                    s += emitPattern(*p.args[i]);
                }
                return s + "}";
            }
            case PatKind::List: {
                if (p.ofString) {
                    return emitStringPattern(p);
                }
                if (p.ofBytes) {
                    return emitBytesPattern(p);
                }
                if (p.args.empty() && !p.rest) {
                    return "[]";
                }
                std::string s = "[";
                for (size_t i = 0; i < p.args.size(); i++) {
                    if (i) {
                        s += ", ";
                    }
                    s += emitPattern(*p.args[i]);
                }
                if (p.rest) {
                    s += "|" + emitPattern(*p.rest);
                }
                return s + "]";
            }
        }
        return "_";
    }

    auto emitMatch(const Match& m) -> std::string {
        // Single subject: `case S of P -> ... end`. Multiple subjects use Core
        // Erlang's value-list dispatch: `case <S1,S2> of <P1,P2> -> ... end`
        // (range-pattern matches lower to a 2-subject <first,last> dispatch).
        bool multi = m.subjects.size() > 1;
        auto seq = [&](auto&& emitOne, size_t n, auto&& get) {
            std::string s;
            for (size_t i = 0; i < n; i++) {
                if (i) {
                    s += ", ";
                }
                s += emitOne(get(i));
            }
            return s;
        };
        std::string subj =
            multi ? "<" +
                        seq([&](const ExprPtr& e) { return emit(e); }, m.subjects.size(),
                            [&](size_t i) -> const ExprPtr& { return m.subjects[i]; }) +
                        ">"
                  : emit(m.subjects[0]);
        std::string out = "case " + subj + " of\n";
        for (const auto& cl : m.clauses) {
            beginPatGuards();
            std::string pat =
                multi ? "<" +
                            seq([&](const PatternPtr& p) { return emitPattern(*p); },
                                cl.patterns.size(),
                                [&](size_t i) -> const PatternPtr& { return cl.patterns[i]; }) +
                            ">"
                      : emitPattern(*cl.patterns[0]);
            out += "  " + pat;
            const auto lets = takeCharLets();
            out += " when " + withCharLets(lets, takePatGuards(cl.guard ? emit(*cl.guard) : ""));
            out += " ->\n    " + withCharLets(lets, emit(cl.body)) + "\n";
        }
        out += "end";
        return out;
    }

    // Native Core Erlang `receive`. Plain clauses match raw messages; a
    // sender-binding receive matches the conventional {SenderPid, Payload}.
    auto emitReceive(const Receive& r) -> std::string {
        std::string out = "receive\n";
        for (const auto& cl : r.clauses) {
            beginPatGuards();
            std::string pat = emitPattern(*cl.pattern);
            const auto lets = takeCharLets();
            if (r.senderVar) {
                out += "  {" + erlVar(*r.senderVar) + ", " + pat + "}";
            } else {
                out += "  " + pat;
            }
            std::string guard =
                r.senderVar ? "call 'erlang':'is_pid'(" + erlVar(*r.senderVar) + ")" : "";
            if (cl.guard) {
                const auto test = emit(*cl.guard);
                guard = guard.empty() ? test : "call 'erlang':'and'(" + guard + ", " + test + ")";
            }
            out += " when " + takePatGuards(guard) + " ->\n    " +
                   withCharLets(lets, emit(cl.body)) + "\n";
        }
        if (r.timeout && r.afterBody) {
            out += "after " + emit(*r.timeout) + " ->\n    " + emit(*r.afterBody);
        } else {
            out += "after 'infinity' ->\n    'true'";
        }
        return out;
    }

    auto emit(const ExprPtr& e) -> std::string {
        // Past what the stack holds: refused like lowering refuses it.
        if (kex::stack::nearEnd()) {
            throw LowerError(diag::Code::NestedTooDeepToCompile);
        }
        return std::visit(
            [&](const auto& n) -> std::string {
                using T = std::decay_t<decltype(n)>;
                if constexpr (std::is_same_v<T, Lit>) {
                    return emitLit(n);
                } else if constexpr (std::is_same_v<T, Var>) {
                    return erlVar(n.name);
                } else if constexpr (std::is_same_v<T, Intrinsic>) {
                    return emitIntrinsic(n);
                } else if constexpr (std::is_same_v<T, Call>) {
                    if (n.faultSite.empty()) {
                        return emitCall(n);
                    }
                    // An Erlang BIF raises no message of Kex's for the helper
                    // to place (`badarg`, never a String), nor does a module
                    // that keeps state: the try would only cost, so the call
                    // keeps just its line.
                    if (m_consumed.contains(&n) || primitives::isBuiltIn(n.module) ||
                        names::isErlangStateModule(n.module)) {
                        return atSite(emitCall(n), n.faultSite);
                    }
                    return n.module.empty() ? locatedCall(emitCall(n), n.faultSite)
                                            : locatedRemoteCall(n);
                } else if constexpr (std::is_same_v<T, Let>) {
                    if (auto chain = emitArithChain(n)) {
                        return *chain;
                    }
                    return "let <" + erlVar(n.name) + "> =\n    " + emit(n.value) + "\nin\n" +
                           emit(n.body);
                } else if constexpr (std::is_same_v<T, Match>) {
                    return emitMatch(n);
                } else if constexpr (std::is_same_v<T, Receive>) {
                    return emitReceive(n);
                } else if constexpr (std::is_same_v<T, FieldGet>) {
                    return "call 'erlang':'element'(" + std::to_string(n.position) + ", " +
                           emit(n.record) + ")";
                } else if constexpr (std::is_same_v<T, Convert>) {
                    return emit(n.value);
                } else if constexpr (std::is_same_v<T, MakeTuple>) {
                    std::string s = "{";
                    for (size_t i = 0; i < n.elements.size(); i++) {
                        if (i) {
                            s += ", ";
                        }
                        s += emit(n.elements[i]);
                    }
                    return s + "}";
                } else if constexpr (std::is_same_v<T, MakeList>) {
                    if (n.elements.empty() && !n.rest) {
                        return "[]";
                    }
                    std::string s = "[";
                    for (size_t i = 0; i < n.elements.size(); i++) {
                        if (i) {
                            s += ", ";
                        }
                        s += emit(n.elements[i]);
                    }
                    if (n.rest) {
                        s += "|" + emit(*n.rest);
                    }
                    return s + "]";
                } else if constexpr (std::is_same_v<T, Construct>) {
                    if (n.args.empty()) {
                        return "'" + n.tag + "'";
                    }
                    std::string s = "{'" + n.tag + "'";
                    for (const auto& a : n.args) {
                        s += ", " + emit(a);
                    }
                    return s + "}";
                } else if constexpr (std::is_same_v<T, Lambda>) {
                    const ArithScope arith(*this, ArithChecks::PerRun);
                    std::string head = "(";
                    for (size_t i = 0; i < n.params.size(); i++) {
                        if (i) {
                            head += ", ";
                        }
                        head += erlVar(n.params[i]);
                    }
                    head += ")";
                    // A `return` in a block leaves the function the block was
                    // written in, Ruby-style (kexhq/kex#408). It used to follow
                    // the enclosing function's mode by accident: a throw past the
                    // fun when that function had an early return of its own, and
                    // a plain block value when it had none.
                    //
                    // With no enclosing function to name (a block at a module's
                    // top level), the block is its own return scope.
                    if (m_returnTag.empty() || n.ownReturnScope) {
                        const bool saved = m_returnThrows;
                        m_returnThrows = false;
                        auto own = emitClauseBody(n.body);
                        m_returnThrows = saved;
                        return "fun " + head + " ->\n    " + own;
                    }
                    const bool saved = m_returnThrows;
                    const bool savedBlock = m_inBlock;
                    m_returnThrows = true;
                    m_inBlock = true;
                    auto body = emit(n.body);
                    m_returnThrows = saved;
                    m_inBlock = savedBlock;
                    if (hasReturn(n.body)) {
                        body = wrapBlockReturnCatch(body, m_returnTag);
                    }
                    return "fun " + head + " ->\n    " + body;
                } else if constexpr (std::is_same_v<T, CallIndirect>) {
                    std::string args;
                    for (size_t i = 0; i < n.args.size(); i++) {
                        if (i) {
                            args += ", ";
                        }
                        args += emit(n.args[i]);
                    }
                    // A function value is called with the arity it has when that
                    // matches (the fast path, a plain apply); otherwise through
                    // applyFlexible, which fills a partial application in over
                    // several calls or feeds a returned function the rest. A
                    // curried capture used to be nested one-argument funs, so the
                    // runtime calling a `~handler(x)` route with (request,
                    // context) got `badarity` (kexhq/kex#408).
                    const auto callee = uniq("_Callee");
                    const auto count = std::to_string(n.args.size());
                    const auto lined = [&](const std::string& call) {
                        return n.faultSite.empty() ? call : atSite(call, n.faultSite);
                    };
                    auto applied = "let <" + callee + "> = " + emit(n.callee) +
                                   "\n"
                                   "in case call 'erlang':'is_function'(" +
                                   callee + ", " + count +
                                   ") of\n"
                                   "  <'true'> when 'true' -> " +
                                   lined("apply " + callee + "(" + args + ")") +
                                   "\n"
                                   "  <" +
                                   uniq("_NotArity") + "> when 'true' -> " +
                                   lined(
                                       "call 'kex_intrinsic_fun':'applyFlexible'(" + callee +
                                       ", [" + args + "])") +
                                   "\n"
                                   "end";
                    return applied;
                } else if constexpr (std::is_same_v<T, LetRec>) {
                    std::string head = "(";
                    for (size_t i = 0; i < n.params.size(); i++) {
                        if (i) {
                            head += ", ";
                        }
                        head += erlVar(n.params[i]);
                    }
                    head += ")";
                    return "letrec '" + n.name + "'/" + std::to_string(n.params.size()) +
                           " =\n"
                           "  fun " +
                           head + " ->\n    " + emit(n.funBody) +
                           "\n"
                           "in\n" +
                           emit(n.contBody);
                } else if constexpr (std::is_same_v<T, Return>) {
                    // In a function that has any early return, a Return throws so
                    // it escapes nested contexts (a match arm whose value is
                    // consumed by an enclosing `let`); the function-body try/catch
                    // turns it back into the result. In a return-free tail spot
                    // it's just the value.
                    if (m_inBlock && !m_returnTag.empty()) {
                        return "call 'erlang':'throw'({'kex_return', " + m_returnTag + ", " +
                               emit(n.value) + "})";
                    }
                    if (m_returnThrows) {
                        return "call 'erlang':'throw'({'kex_return', " + emit(n.value) + "})";
                    }
                    return emit(n.value);
                } else if constexpr (std::is_same_v<T, TryThrow>) {
                    return "call 'erlang':'throw'({'kex_try_error', " + emit(n.error) + "})";
                } else if constexpr (std::is_same_v<T, TryCatch>) {
                    std::string errVar = uniq("_TryErr");
                    std::string cls = uniq("_Cls"), rsn = uniq("_Rsn"), trc = uniq("_Trc");
                    std::string rv = uniq("_TryRV");
                    std::string trcAlias = uniq("_TrcA");
                    std::string c2 = uniq("_C"), r2 = uniq("_R"), tr2 = uniq("_Tr");

                    std::string body = emit(n.body);

                    std::string catchBody = "case " + errVar + " of\n";
                    for (size_t i = 0; i < n.clauses.size(); i++) {
                        beginPatGuards();
                        std::string cpat = emitPattern(*n.clauses[i].patterns[0]);
                        const auto lets = takeCharLets();
                        catchBody += "      " + cpat;
                        catchBody += " when " + takePatGuards("") + " -> " +
                                     withCharLets(lets, emit(n.clauses[i].body));
                        if (i + 1 < n.clauses.size()) {
                            catchBody += "\n";
                        }
                    }
                    // The rescue patterns may not be exhaustive. A non-exhaustive
                    // `case` in a catch handler both mismatches the interpreter
                    // (which re-throws an unmatched error, evaluator.cxx evalRescue)
                    // and trips erlc's try-state checker (ambiguous_catch_try_state).
                    // Append an explicit catch-all that re-throws, unless a clause
                    // already catches everything.
                    bool exhaustive = false;
                    for (const auto& cl : n.clauses) {
                        auto k = cl.patterns[0]->kind;
                        if (k == PatKind::Var || k == PatKind::Wild) {
                            exhaustive = true;
                            break;
                        }
                    }
                    if (!exhaustive) {
                        std::string other = freshWild();
                        catchBody += "\n      " + other +
                                     " when 'true' -> call 'erlang':'throw'({'kex_try_error', " +
                                     other + "})";
                    }
                    catchBody += "\n    end";

                    // Rescuable: a Kex failure (`throw {kex_try_error, E}`), an
                    // Erlang `error` — the reason a raising Erlang call (`json:decode`)
                    // or a runtime fault (`badarith`) carries (#326) — and any other
                    // Erlang `throw`, rescued as the thrown value (#400). Kex's own
                    // `kex_return` throws — the function-local `{kex_return, V}`
                    // and a block's `{kex_return, Tag, V}` (kexhq/kex#408) — and
                    // exits re-raise untouched. Rescuing the tagged form turned a
                    // block's `return` into `Error({kex_return, ...})`.
                    std::string tryErr = uniq("_E"), erlErr = uniq("_E"), erlTrc = uniq("_TrcE");
                    std::string returned = uniq("_Ret"), retTrc = uniq("_TrcR");
                    std::string tag = uniq("_Tag"), tagged = uniq("_Ret"),
                                taggedTrc = uniq("_TrcR");
                    std::string thrown = uniq("_E"), thrTrc = uniq("_TrcT");
                    std::string unrescuable = freshWild();
                    return "try\n    " + body +
                           "\n"
                           "of <" +
                           rv + "> -> " + rv +
                           "\n"
                           "catch <" +
                           cls + ", " + rsn + ", " + trc +
                           "> ->\n"
                           "  case case <" +
                           cls + ", " + rsn + ", " + trc +
                           "> of\n"
                           "      <'throw', {'kex_try_error', " +
                           tryErr + "}, " + trcAlias +
                           "> when 'true' ->\n"
                           "        {'kex_rescuable', " +
                           tryErr +
                           "}\n"
                           "      <'throw', {'kex_return', " +
                           returned + "}, " + retTrc +
                           "> when 'true' ->\n"
                           "        'kex_unrescuable'\n"
                           "      <'throw', {'kex_return', " +
                           tag + ", " + tagged + "}, " + taggedTrc +
                           "> when 'true' ->\n"
                           "        'kex_unrescuable'\n"
                           "      <'throw', " +
                           thrown + ", " + thrTrc +
                           "> when 'true' ->\n"
                           "        " +
                           (n.tryOnly ? std::string("'kex_unrescuable'")
                                      : "{'kex_rescuable', " + thrown + "}") +
                           "\n"
                           "      <'error', " +
                           erlErr + ", " + erlTrc +
                           "> when 'true' ->\n"
                           "        " +
                           (n.tryOnly
                                ? std::string("'kex_unrescuable'")
                                : "{'kex_rescuable', call 'kex_intrinsic_fun':'placed'(" + erlErr +
                                      ", primop 'build_stacktrace'(" + erlTrc + "))}") +
                           "\n"
                           "      <" +
                           c2 + ", " + r2 + ", " + tr2 +
                           "> when 'true' -> 'kex_unrescuable'\n"
                           "    end of\n"
                           "    {'kex_rescuable', " +
                           errVar +
                           "} when 'true' ->\n"
                           "    " +
                           catchBody +
                           "\n"
                           "    " +
                           unrescuable + " when 'true' -> primop 'raise'(" + trc + ", " + rsn +
                           ")\n"
                           "  end";
                } else {
                    return "call 'erlang':'error'('ir_unimplemented')";
                }
            },
            e->node);
    }

    // A constant, a free function of no parameters, is pure: it answers the
    // same value every time. One that does work to build it (calls, loops)
    // builds it once, on first use, and keeps it in `persistent_term`, which
    // answers it without a copy. A constant of data alone is a literal erlc
    // makes, costing nothing, and is left as it is.
    auto cachesValue(const FunDef& fn) const -> bool {
        if (fn.arity != 0 || !fn.isFreeFunction || fn.clauses.size() != 1 ||
            fn.name == names::kMainFunction || fn.name.starts_with("__")) {
            return false;
        }
        const auto& body = *fn.clauses[0].body;
        return doesWork(body) && !leavesOrWaits(body);
    }

    // `body`, built once: filed under this module, the constant and the
    // body's digest, so a module reloaded with another body does not answer
    // the old value. A second process building it first puts an equal
    // value, which `persistent_term:put` leaves as it is.
    auto cachedConstant(const FunDef& fn, const std::string& body) const -> std::string {
        const auto key = "{'" + names::kConstantKey + "', '" + m_moduleName + "', '" + fn.name +
                         "', '" + digest(body) + "'}";
        return "case call 'persistent_term':'get'(" + key + ", '" + names::kConstantUnset +
               "') of\n      <'" + names::kConstantUnset +
               "'> when 'true' ->\n        let <_Built> =\n    " + body +
               "\n        in do call 'persistent_term':'put'(" + key +
               ", _Built) _Built\n      <_Kept> when 'true' -> _Kept\n    end";
    }

    auto emitFunction(const FunDef& fn, std::vector<std::pair<std::string, int>>& exports)
        -> std::string {
        exports.push_back({fn.name, fn.arity});
        const ArithScope arith(*this, fn.arithChecks);
        std::ostringstream out;
        out << "'" << fn.name << "'/" << fn.arity << " =\n";

        // Fast path: exactly one clause with only var/wildcard params → a bare
        // fun, no case dispatch.
        const auto& cl0 = fn.clauses[0];
        bool singleSimple =
            fn.clauses.size() == 1 && !cl0.guard &&
            std::all_of(cl0.params.begin(), cl0.params.end(), [](const PatternPtr& p) {
                return p->kind == PatKind::Var || p->kind == PatKind::Wild;
            });
        if (singleSimple) {
            std::string head = "(";
            for (size_t i = 0; i < cl0.params.size(); i++) {
                if (i) {
                    head += ", ";
                }
                head += cl0.params[i]->kind == PatKind::Wild ? "_W" + std::to_string(i)
                                                             : erlVar(cl0.params[i]->name);
            }
            head += ")";
            const auto body = emitClauseBody(cl0.body);
            out << "  fun " << head << " ->\n    "
                << (cachesValue(fn) ? cachedConstant(fn, body) : body) << "\n";
            return out.str();
        }

        // General: dispatch clauses on the argument value-list.
        std::string head = "(", subj = "<";
        for (int i = 0; i < fn.arity; i++) {
            if (i) {
                head += ", ";
                subj += ", ";
            }
            head += "_Arg" + std::to_string(i);
            subj += "_Arg" + std::to_string(i);
        }
        head += ")";
        subj += ">";
        out << "  fun " << head << " ->\n";
        out << "    case " << subj << " of\n";
        for (const auto& cl : fn.clauses) {
            beginPatGuards();
            std::string pats = "<";
            for (size_t i = 0; i < cl.params.size(); i++) {
                if (i) {
                    pats += ", ";
                }
                pats += emitPattern(*cl.params[i]);
            }
            pats += ">";
            out << "      " << pats;
            const auto lets = takeCharLets();
            out << " when " << withCharLets(lets, takePatGuards(cl.guard ? emit(*cl.guard) : ""));
            out << " ->\n        " << withCharLets(lets, emitClauseBody(cl.body)) << "\n";
        }
        // Non-exhaustive fallback: distinct fresh wildcards (a bare `_`
        // repeated in a value-list is a duplicate-variable error). Skip it
        // when the last clause is already an unguarded catch-all — the
        // fallback would be a dead clause there.
        const auto& last = fn.clauses.back();
        bool lastIsCatchAll =
            !last.guard &&
            std::all_of(last.params.begin(), last.params.end(), [](const PatternPtr& p) {
                return p->kind == PatKind::Var || p->kind == PatKind::Wild;
            });
        if (!lastIsCatchAll) {
            out << "      <";
            for (int i = 0; i < fn.arity; i++) {
                if (i) {
                    out << ", ";
                }
                out << "_Wf" << i;
            }
            out << "> when 'true' -> call 'erlang':'error'('function_clause')\n";
        }
        out << "    end\n";
        return out.str();
    }
};

} // namespace

auto emitCore(const Module& mod) -> EmitResult {
    Emitter em;
    em.m_moduleName = mod.name;
    for (const auto& fn : mod.functions) {
        for (const auto& clause : fn.clauses) {
            if (clause.guard) {
                collectConsumed(*clause.guard, true, em.m_consumed);
            }
            collectConsumed(clause.body, false, em.m_consumed);
        }
    }
    std::vector<std::pair<std::string, int>> exports;
    std::vector<std::string> fns;
    for (const auto& fn : mod.functions) {
        fns.push_back(em.emitFunction(fn, exports));
    }

    if (!em.m_sites.empty()) {
        exports.push_back({"__kexSites", 0});
    }
    exports.push_back({"module_info", 0});
    exports.push_back({"module_info", 1});

    std::ostringstream out;
    out << "module '" << mod.name << "' [";
    for (size_t i = 0; i < exports.size(); i++) {
        if (i) {
            out << ", ";
        }
        out << "'" << exports[i].first << "'/" << exports[i].second;
    }
    out << "]\n  attributes [";
    bool firstAttribute = true;
    auto attribute = [&](const std::string& name, const std::string& value) {
        out << (firstAttribute ? "" : ", ") << "'" << name << "' = " << value;
        firstAttribute = false;
    };
    if (auto slots = mod.servingSlots.find(mod.name); slots != mod.servingSlots.end()) {
        std::string value = "[";
        bool firstType = true;
        for (const auto& [type, names] : slots->second) {
            value += (firstType ? "{'" : ", {'") + type + "', [";
            firstType = false;
            for (size_t i = 0; i < names.size(); i++) {
                value += (i ? ", '" : "'") + names[i] + "'";
            }
            value += "]}";
        }
        attribute("kex_serving_slots", value + "]");
    }
    if (auto upgrades = mod.servingUpgrades.find(mod.name); upgrades != mod.servingUpgrades.end()) {
        std::string value = "[";
        for (const auto& type : upgrades->second) {
            value += (value.size() > 1 ? ", '" : "'") + type + "'";
        }
        attribute("kex_serving_upgrade", value + "]");
    }
    if (auto hooks = mod.servingHooks.find(mod.name); hooks != mod.servingHooks.end()) {
        std::string value = "[";
        bool firstType = true;
        for (const auto& [type, names] : hooks->second) {
            value += (firstType ? "{'" : ", {'") + type + "', [";
            firstType = false;
            bool firstName = true;
            for (const auto& hook : names) {
                // `stopping/1`: the hook and how many parameters it declares.
                const auto slash = hook.find('/');
                value += std::string(firstName ? "" : ", ") + "{'" + hook.substr(0, slash) + "', " +
                         hook.substr(slash + 1) + "}";
                firstName = false;
            }
            value += "]}";
        }
        attribute("kex_serving_hooks", value + "]");
    }
    out << "]\n\n";
    for (const auto& f : fns) {
        out << f << "\n";
    }
    out << em.locatedHelpers();
    if (!em.m_sites.empty()) {
        out << em.sitesFunction();
    }
    out << "'module_info'/0 =\n  fun () ->\n    call 'erlang':'get_module_info'('" << mod.name
        << "')\n";
    out << "'module_info'/1 =\n  fun (_Key) ->\n    call 'erlang':'get_module_info'('" << mod.name
        << "', _Key)\n";
    out << "end\n";

    EmitResult r;
    r.source = out.str();
    r.moduleName = mod.name;
    r.mainArity = mod.mainArity;
    // A dispatcher's routes hold only as its function's first clause: one
    // merged in ahead (a bare definition of the same name) answers first.
    for (const auto& fn : mod.functions) {
        if (!fn.clauses.empty()) {
            for (const auto& route : fn.clauses.front().routes) {
                r.routedImplementations.insert({route, fn.arity});
            }
        }
    }
    return r;
}

} // namespace kex::ir

namespace kex::ir {

auto emitModules(std::vector<Module>& modules) -> std::vector<EmitResult> {
    auto pipeline = buildModulePipeline();
    ModuleAnalysisManager analyses(&pass::standardCallbacks());
    std::vector<EmitResult> emitted;
    emitted.reserve(modules.size());
    for (auto& module : modules) {
        pipeline.run(module, analyses);
        analyses.clear(module);
        emitted.push_back(emitCore(module));
    }
    return emitted;
}

} // namespace kex::ir
