#pragma once
#include <cctype>
#include <optional>
#include <string>

// Structural traversal of the expression tree: the one place that knows which
// fields of which Expr kinds hold sub-expressions. A pass spells out only the
// kinds it treats specially and hands every other node here, so a new kind is
// one edit instead of one per walker (where a forgotten walker silently skips
// whatever the new kind contains).

#include "ast.hxx"
#include "../common/name_case.hxx"
#include "../common/well_known.hxx"

#include <type_traits>

namespace kex::ast {

namespace detail {

template <typename E>
using ExprPtrOf = std::conditional_t<std::is_const_v<E>, const ExprPtr, ExprPtr>;

} // namespace detail

// Calls `visit` on every expression directly nested in `expr`, in source
// order: operands, arguments, bodies, match/receive clause guards and bodies,
// rescue arms, block arguments. `visit` receives the owning pointer
// (`ExprPtr&`, or `const ExprPtr&` for a const `expr`), so a rewrite can
// replace a child in place. Null children are skipped. Type annotations,
// patterns and declarations are not expressions and are not visited.
template <typename E, typename Visit>
auto forEachChild(E& expr, Visit&& visit) -> void {
    using Ptr = detail::ExprPtrOf<E>;
    auto one = [&](Ptr& child) {
        if (child) {
            visit(child);
        }
    };
    auto maybe = [&](auto& child) {
        if (child) {
            one(*child);
        }
    };
    auto all = [&](auto& children) {
        for (auto& child : children) {
            one(child);
        }
    };
    auto clauses = [&](auto& list) {
        for (auto& clause : list) {
            maybe(clause.guard);
            one(clause.body);
        }
    };
    auto rescue = [&](auto& block) {
        clauses(block.clauses);
        all(block.catchAllBody);
        one(block.inlineReturnExpr);
    };
    std::visit(
        [&](auto& node) {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, StringLiteral> || std::is_same_v<T, TaggedLiteral>) {
                all(node.values);
            } else if constexpr (std::is_same_v<T, MethodCall>) {
                one(node.receiver);
                all(node.args);
                for (auto& [_, value] : node.namedArgs) {
                    one(value);
                }
                maybe(node.block);
            } else if constexpr (std::is_same_v<T, FunctionCall>) {
                all(node.args);
                for (auto& [_, value] : node.namedArgs) {
                    one(value);
                }
                maybe(node.block);
            } else if constexpr (std::is_same_v<T, RecordConstruction>) {
                for (auto& field : node.fields) {
                    one(field.value);
                }
            } else if constexpr (std::is_same_v<T, BinaryOp>) {
                one(node.left);
                one(node.right);
            } else if constexpr (std::is_same_v<T, UnaryOp>) {
                one(node.operand);
            } else if constexpr (std::is_same_v<T, TupleExpr>) {
                all(node.elements);
            } else if constexpr (std::is_same_v<T, ListExpr>) {
                all(node.elements);
                maybe(node.rest);
            } else if constexpr (std::is_same_v<T, MapExpr>) {
                for (auto& entry : node.entries) {
                    one(entry.key);
                    one(entry.value);
                }
            } else if constexpr (std::is_same_v<T, RangeExpr>) {
                one(node.start);
                one(node.end);
            } else if constexpr (std::is_same_v<T, IfExpr>) {
                one(node.condition);
                all(node.thenBody);
                for (auto& [condition, body] : node.elifs) {
                    one(condition);
                    all(body);
                }
                if (node.elseBody) {
                    all(*node.elseBody);
                }
            } else if constexpr (std::is_same_v<T, MatchExpr>) {
                one(node.subject);
                clauses(node.clauses);
            } else if constexpr (std::is_same_v<T, ReceiveExpr>) {
                clauses(node.clauses);
                maybe(node.timeout);
                maybe(node.afterBody);
            } else if constexpr (
                std::is_same_v<T, LoopExpr> || std::is_same_v<T, SpawnExpr> ||
                std::is_same_v<T, BlockExpr> || std::is_same_v<T, UsingExpr>) {
                all(node.body);
            } else if constexpr (std::is_same_v<T, WhileExpr>) {
                one(node.condition);
                all(node.body);
            } else if constexpr (
                std::is_same_v<T, LetExpr> || std::is_same_v<T, VarExpr> ||
                std::is_same_v<T, AssignExpr> || std::is_same_v<T, ReturnExpr>) {
                one(node.value);
            } else if constexpr (std::is_same_v<T, Lambda>) {
                all(node.body);
                if (node.rescue) {
                    rescue(*node.rescue);
                }
            } else if constexpr (std::is_same_v<T, ShorthandLambda>) {
                one(node.lambda);
            } else if constexpr (std::is_same_v<T, SpreadExpr>) {
                one(node.inner);
            } else if constexpr (std::is_same_v<T, TrailingIf>) {
                one(node.expr);
                one(node.condition);
            } else if constexpr (std::is_same_v<T, ThenElseExpr>) {
                one(node.condition);
                one(node.thenExpr);
                one(node.elseExpr);
            } else if constexpr (std::is_same_v<T, CurryExpr>) {
                for (auto& group : node.argGroups) {
                    all(group);
                }
            } else if constexpr (std::is_same_v<T, TryExpr>) {
                one(node.operand);
            } else if constexpr (std::is_same_v<T, TryingExpr>) {
                all(node.body);
                rescue(node.rescue);
            } else if constexpr (std::is_same_v<T, GeneratedDecl>) {
                one(node.name);
            } else if constexpr (std::is_same_v<T, WithExpr>) {
                one(node.value);
                all(node.body);
            } else {
                // No sub-expressions: literals, identifiers, `this`,
                // break/next, the curry placeholder, error nodes. Listed so
                // a new kind that has some fails here, not silently.
                static_assert(
                    std::is_same_v<T, IntLiteral> || std::is_same_v<T, FloatLiteral> ||
                        std::is_same_v<T, CharLiteral> || std::is_same_v<T, BoolLiteral> ||
                        std::is_same_v<T, AtomLiteral> || std::is_same_v<T, Identifier> ||
                        std::is_same_v<T, UpperIdentifier> || std::is_same_v<T, ThisExpr> ||
                        std::is_same_v<T, BreakExpr> || std::is_same_v<T, NextExpr> ||
                        std::is_same_v<T, CurryPlaceholder> || std::is_same_v<T, ErrorNode>,
                    "ast::forEachChild: a new Expr kind must say what it nests");
            }
        },
        expr.kind);
}

// The children of `expr` whose VALUE it uses, as opposed to statements it
// runs: an assignment's value, a call's receiver and arguments (not its
// block), operands, and the elements of a literal. An assignment among them
// is an expression with the value assigned (`send(total = total + i)`); one
// in a body is a statement. `shortCircuit` false leaves out the right
// operand of `&&`/`||`, which may not run, for a caller that needs each
// operand evaluated exactly once whenever `expr` is; the left always runs.
template <typename Visit>
auto forEachOperand(const Expr& expr, Visit&& visit, bool shortCircuit = true) -> void {
    std::visit(
        [&](const auto& node) {
            using T = std::decay_t<decltype(node)>;
            if constexpr (
                std::is_same_v<T, AssignExpr> || std::is_same_v<T, LetExpr> ||
                std::is_same_v<T, VarExpr>) {
                if (node.value) {
                    visit(node.value);
                }
            } else if constexpr (std::is_same_v<T, MethodCall> || std::is_same_v<T, FunctionCall>) {
                if constexpr (std::is_same_v<T, MethodCall>) {
                    if (node.receiver) {
                        visit(node.receiver);
                    }
                }
                for (const auto& argument : node.args) {
                    if (argument) {
                        visit(argument);
                    }
                }
                for (const auto& [_, value] : node.namedArgs) {
                    if (value) {
                        visit(value);
                    }
                }
            } else if constexpr (std::is_same_v<T, BinaryOp>) {
                if (shortCircuit ||
                    (node.op != TokenType::AmpAmp && node.op != TokenType::PipePipe)) {
                    kex::ast::forEachChild(expr, visit);
                } else if (node.left) {
                    visit(node.left);
                }
            } else if constexpr (
                std::is_same_v<T, UnaryOp> || std::is_same_v<T, TupleExpr> ||
                std::is_same_v<T, ListExpr> || std::is_same_v<T, RecordConstruction> ||
                std::is_same_v<T, StringLiteral>) {
                kex::ast::forEachChild(expr, visit);
            }
        },
        expr.kind);
}

// Whether `predicate` holds for `expr` or any expression nested in it,
// pre-order; stops at the first hit.
template <typename Predicate>
auto anyExpr(const Expr& expr, Predicate&& predicate) -> bool {
    if (predicate(expr)) {
        return true;
    }
    bool found = false;
    forEachChild(expr, [&](const ExprPtr& child) { found = found || anyExpr(*child, predicate); });
    return found;
}

// Calls `onGuard(const Expr&)` on every match and receive clause guard in
// `expr`, at any depth. A guard's own sub-expressions are the callback's to
// walk: a guard nested inside a guard is not a separate one.
template <typename OnGuard>
auto forEachGuard(const Expr& expr, OnGuard&& onGuard) -> void {
    auto clauses = [&](const auto& list) {
        for (const auto& clause : list) {
            if (clause.guard && *clause.guard) {
                onGuard(**clause.guard);
            }
            if (clause.body) {
                forEachGuard(*clause.body, onGuard);
            }
        }
    };
    if (const auto* match = std::get_if<MatchExpr>(&expr.kind)) {
        if (match->subject) {
            forEachGuard(*match->subject, onGuard);
        }
        clauses(match->clauses);
        return;
    }
    if (const auto* receive = std::get_if<ReceiveExpr>(&expr.kind)) {
        clauses(receive->clauses);
        if (receive->timeout && *receive->timeout) {
            forEachGuard(**receive->timeout, onGuard);
        }
        if (receive->afterBody && *receive->afterBody) {
            forEachGuard(**receive->afterBody, onGuard);
        }
        return;
    }
    forEachChild(expr, [&](const ExprPtr& child) { forEachGuard(*child, onGuard); });
}

// Calls `visit(const Node&)` on every `Node` (a FunctionDef or a RecordDef)
// `program` declares: at top level, in modules at any depth, in `make` and
// visibility blocks inside either, and a trait's default methods.
template <typename Node, typename Visit>
auto forEachDeclared(const Program& program, Visit&& visit) -> void {
    auto items = [&](auto& self, const auto& list) -> void {
        for (const auto& item : list) {
            std::visit(
                [&](const auto& node) {
                    using T = std::decay_t<decltype(node)>;
                    if constexpr (std::is_same_v<T, std::unique_ptr<Node>>) {
                        if (node) {
                            visit(*node);
                        }
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<ModuleDef>>) {
                        if (node) {
                            self(self, node->body);
                        }
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<MakeDef>>) {
                        if (node) {
                            self(self, node->body);
                        }
                    } else if constexpr (
                        std::is_same_v<T, std::unique_ptr<TraitDef>> &&
                        std::is_same_v<Node, FunctionDef>) {
                        if (node) {
                            for (const auto& member : node->body) {
                                if (const auto* fn =
                                        std::get_if<std::unique_ptr<FunctionDef>>(&member);
                                    fn && *fn) {
                                    visit(**fn);
                                }
                            }
                        }
                    } else if constexpr (std::is_same_v<T, std::unique_ptr<VisibilityBlock>>) {
                        if (node) {
                            self(self, node->items);
                        }
                    }
                },
                item);
        }
    };
    items(items, program.items);
}

// `type` and every type expression nested in it, outermost first.
template <typename Visit>
auto forEachTypeExpr(const TypeExpr& type, const Visit& visit) -> void {
    visit(type);
    const auto each = [&](const TypeExprPtr& child) {
        if (child) {
            forEachTypeExpr(*child, visit);
        }
    };
    std::visit(
        [&](const auto& node) {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, GenericType>) {
                for (const auto& arg : node.args) {
                    each(arg);
                }
            } else if constexpr (std::is_same_v<T, FunctionType>) {
                each(node.param);
                each(node.result);
            } else if constexpr (std::is_same_v<T, TupleType>) {
                for (const auto& element : node.elements) {
                    each(element);
                }
            } else if constexpr (std::is_same_v<T, ListType>) {
                each(node.element);
            } else if constexpr (std::is_same_v<T, MapType>) {
                each(node.key);
                each(node.value);
            } else if constexpr (
                std::is_same_v<T, UnionType> || std::is_same_v<T, IntersectionType>) {
                each(node.left);
                each(node.right);
            } else if constexpr (std::is_same_v<T, RecordType>) {
                for (const auto& [_, field] : node.fields) {
                    each(field);
                }
            } else if constexpr (std::is_same_v<T, OptionalType>) {
                each(node.inner);
            } else if constexpr (std::is_same_v<T, BlockType>) {
                each(node.inner);
                for (const auto& param : node.params) {
                    each(param);
                }
            }
        },
        type.kind);
}

// Every function `program` defines (forEachDeclared).
template <typename Visit>
auto forEachFunction(const Program& program, Visit&& visit) -> void {
    forEachDeclared<FunctionDef>(program, std::forward<Visit>(visit));
}

// Calls `visit(const Expr&)` on each top-level expression of everything that
// runs: function clauses (wherever `forEachFunction` finds them), their
// parameters' defaults, record fields' defaults, and main blocks.
template <typename Visit>
auto forEachBodyExpr(const Program& program, Visit&& visit) -> void {
    forEachFunction(program, [&](const FunctionDef& function) {
        for (const auto& clause : function.clauses) {
            for (const auto& param : clause.params) {
                if (param.defaultValue && *param.defaultValue) {
                    visit(**param.defaultValue);
                }
            }
            for (const auto& expr : clause.body) {
                if (expr) {
                    visit(*expr);
                }
            }
        }
    });
    forEachDeclared<RecordDef>(program, [&](const RecordDef& record) {
        for (const auto& field : record.fields) {
            if (field.defaultValue && *field.defaultValue) {
                visit(**field.defaultValue);
            }
        }
    });
    for (const auto& item : program.items) {
        if (const auto* main = std::get_if<std::unique_ptr<MainBlock>>(&item); main && *main) {
            for (const auto& expr : (*main)->body) {
                if (expr) {
                    visit(*expr);
                }
            }
        }
    }
}

} // namespace kex::ast

namespace kex::ast {

// The module path a receiver chain spells out — `App.Helper` for the
// receiver of `App.Helper.hint(...)` — or nullopt when it is not one: every
// segment a capitalized, argument-less name. A lowercase segment is a call:
// taken for a module, `App.Helper.hint.upcase` (and `"${App.Helper.hint}"`,
// which desugars the same way) recorded `App.Helper.hint` as the module to
// load, and `App.Helper` itself was never found.
inline auto writtenModulePath(const Expr& receiver) -> std::optional<std::string> {
    if (const auto* root = std::get_if<UpperIdentifier>(&receiver.kind)) {
        return root->name;
    }
    const auto* segment = std::get_if<MethodCall>(&receiver.kind);
    if (!segment || !segment->receiver || !segment->args.empty() || !segment->namedArgs.empty() ||
        segment->block || segment->method.empty() || !kex::startsUppercase(segment->method)) {
        return std::nullopt;
    }
    auto parent = writtenModulePath(*segment->receiver);
    return parent ? std::optional<std::string>{*parent + "." + segment->method} : std::nullopt;
}

// The interop path a receiver chain spells out: `BEAM` itself, or `BEAM.lists`
// of `BEAM.lists.reverse(xs)`, whose segments are the backend's own names,
// lowercase or not. "" for anything else.
inline auto writtenForeignPath(const Expr& receiver) -> std::string {
    if (const auto* upper = std::get_if<UpperIdentifier>(&receiver.kind)) {
        return upper->name == names::kForeignRoot ? upper->name : std::string{};
    }
    if (const auto* call = std::get_if<MethodCall>(&receiver.kind)) {
        if (call->args.empty() && call->namedArgs.empty() && !call->block && call->receiver &&
            !call->parenthesized && call->method != names::kModuleMember) {
            // `BEAM.crypto.module` is the compiler's answer about a module,
            // not a path into it: a call on it is not interop.
            auto parent = writtenForeignPath(*call->receiver);
            if (!parent.empty()) {
                return parent + "." + call->method;
            }
        }
    }
    return {};
}

// Calls `visit(const Pattern&)` on `pattern` and every pattern nested in it,
// outermost first, in source order.
template <typename Visit>
auto forEachSubPattern(const Pattern& pattern, Visit&& visit) -> void {
    visit(pattern);
    auto one = [&](const PatternPtr& nested) {
        if (nested) {
            forEachSubPattern(*nested, visit);
        }
    };
    std::visit(
        [&](const auto& node) {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, ThisPattern>) {
                one(node.inner);
            } else if constexpr (std::is_same_v<T, ConstructorPattern>) {
                for (const auto& nested : node.args) {
                    one(nested);
                }
            } else if constexpr (std::is_same_v<T, TuplePattern>) {
                for (const auto& nested : node.elements) {
                    one(nested);
                }
            } else if constexpr (std::is_same_v<T, RecordPattern>) {
                for (const auto& field : node.fields) {
                    if (field.pattern) {
                        one(*field.pattern);
                    }
                }
            } else if constexpr (std::is_same_v<T, ListPattern>) {
                for (const auto& element : node.elements) {
                    one(element);
                }
                if (node.rest) {
                    one(*node.rest);
                }
            } else if constexpr (std::is_same_v<T, RangePattern>) {
                one(node.start);
                one(node.end);
            }
        },
        pattern.kind);
}

// Calls `visit(const Pattern&)` on each pattern `expr` itself holds (not
// those of nested expressions): an `if let`'s, a match's or receive's clause
// patterns, a `let`'s or `var`'s, and its rescue arms'.
template <typename Visit>
auto forEachOwnedPattern(const Expr& expr, Visit&& visit) -> void {
    auto one = [&](const PatternPtr& pattern) {
        if (pattern) {
            visit(*pattern);
        }
    };
    auto clauses = [&](const std::vector<MatchClause>& list) {
        for (const auto& clause : list) {
            for (const auto& pattern : clause.patterns) {
                one(pattern);
            }
        }
    };
    std::visit(
        [&](const auto& node) {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, IfExpr>) {
                one(node.letPattern);
            } else if constexpr (std::is_same_v<T, MatchExpr> || std::is_same_v<T, ReceiveExpr>) {
                clauses(node.clauses);
            } else if constexpr (std::is_same_v<T, LetExpr> || std::is_same_v<T, VarExpr>) {
                one(node.pattern);
            } else if constexpr (std::is_same_v<T, Lambda>) {
                if (node.rescue) {
                    clauses(node.rescue->clauses);
                }
            } else if constexpr (std::is_same_v<T, TryingExpr>) {
                clauses(node.rescue.clauses);
            }
        },
        expr.kind);
}

} // namespace kex::ast
