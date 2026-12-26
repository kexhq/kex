#include "compile_time.hxx"

#include "../ast/function_groups.hxx"
#include "../ast/walk.hxx"

#include <algorithm>
#include <iterator>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace kex::hir {

namespace {

template <typename Node>
constexpr bool isDeclaration = std::is_same_v<Node, std::unique_ptr<ast::FunctionDef>> ||
                               std::is_same_v<Node, std::unique_ptr<ast::MakeDef>> ||
                               std::is_same_v<Node, std::unique_ptr<ast::RecordDef>> ||
                               std::is_same_v<Node, std::unique_ptr<ast::TypeDef>>;

// What one block lent the items around it, to be given back by node.
template <typename Item>
struct Loan {
    std::vector<Item>* container = nullptr;
    ast::CompiledBlock* block = nullptr;
    // Each declaration's slot in the block, and the node it holds.
    std::vector<std::pair<std::size_t, const void*>> declarations;
    // Each statement's slot in the block, the wrapper holding it, and its
    // place in the wrapper's body.
    struct Statement {
        std::size_t slot;
        const void* wrapper;
        std::size_t position;
    };
    std::vector<Statement> statements;
};

// The statements of a block at the top level: each a top-level statement,
// as the parser wraps one (a synthetic `main`).
auto wrapStatement(
    std::vector<ast::TopLevelItem>& items, const ast::CompiledBlock& block, ast::ExprPtr statement)
    -> const void* {
    auto main = std::make_unique<ast::MainBlock>();
    main->location = block.location;
    main->synthetic = true;
    main->body.push_back(std::move(statement));
    const void* node = main.get();
    items.emplace_back(std::move(main));
    return node;
}

auto statementOf(ast::TopLevelItem& wrapper, std::size_t) -> ast::ExprPtr& {
    return std::get<std::unique_ptr<ast::MainBlock>>(wrapper)->body.front();
}

auto statementOf(ast::ModuleItem& wrapper, std::size_t position) -> ast::ExprPtr& {
    return std::get<std::unique_ptr<ast::FunctionDef>>(wrapper)->clauses.front().body[position];
}

// A piece of source, by its byte range.
struct Span {
    std::string_view file;
    int start = -1;
    int end = -1;

    auto holds(const SourceLocation& location) const -> bool {
        return location.file == file && location.startOffset >= start && location.startOffset < end;
    }
};

// All that `expr` and what is nested in it cover.
auto spanOf(const ast::Expr& expr) -> Span {
    Span span{expr.location.file, expr.location.startOffset, expr.location.endOffset};
    ast::anyExpr(expr, [&](const ast::Expr& nested) {
        if (nested.location.startOffset >= 0 && nested.location.file == span.file) {
            span.start = span.start < 0 ? nested.location.startOffset
                                        : std::min(span.start, nested.location.startOffset);
            span.end = std::max(span.end, nested.location.endOffset);
        }
        return false;
    });
    return span;
}

// Whether `expr` generates a declaration. The template of one names what is
// known only once it is filled in.
auto generates(const ast::Expr& expr) -> bool {
    return ast::anyExpr(expr, [](const ast::Expr& nested) {
        return std::holds_alternative<ast::GeneratedDecl>(nested.kind);
    });
}

// Whether an error about code that runs in the program is none about code that
// runs while it is built. That code may read the build's settings, and the
// sandbox refuses any other effect as it meets it.
auto allowedAtCompileTime(diag::Code code) -> bool {
    const auto* entry = diag::entry(code);
    return code == diag::Code::BuildArgsAtRuntime || (entry && diag::stageOf(*entry) == "purity");
}

class Lender {
public:
    ~Lender() {
        giveBack(m_topLevel);
        giveBack(m_modules);
    }

    auto lend(std::vector<ast::TopLevelItem>& items) -> void {
        lendFrom(items, m_topLevel);
    }

    // Where the constants and statements lent are written, those that generate
    // left out.
    auto constants() const -> const std::vector<Span>& {
        return m_constants;
    }

    // Leaves the items where they were lent to.
    auto keep() -> void {
        m_topLevel.clear();
        m_modules.clear();
    }

private:
    // `from` is where what holds `value` begins: `let A: Integer = value`.
    auto noteConstant(const ast::Expr& value, const SourceLocation& from) -> void {
        if (generates(value)) {
            return;
        }
        auto span = spanOf(value);
        span.start = std::min(span.start, from.startOffset);
        m_constants.push_back(span);
    }

    template <typename Item>
    auto lendFrom(std::vector<Item>& items, std::vector<Loan<Item>>& loans) -> void {
        const auto count = items.size();
        for (std::size_t index = 0; index < count; ++index) {
            if (auto* module = std::get_if<std::unique_ptr<ast::ModuleDef>>(&items[index]);
                module && *module) {
                lendFrom((*module)->body, m_modules);
            }
            auto* block = std::get_if<std::unique_ptr<ast::CompiledBlock>>(&items[index]);
            if (!block || !*block) {
                continue;
            }
            Loan<Item> loan{&items, block->get(), {}, {}};
            // A module's statements share one body, in order: a module holds
            // no statements of its own.
            std::unique_ptr<ast::FunctionDef> moduleBody;
            for (std::size_t slot = 0; slot < loan.block->items.size(); ++slot) {
                std::visit(
                    [&](auto& node) {
                        using Node = std::decay_t<decltype(node)>;
                        if (!node) {
                            return;
                        }
                        if constexpr (isDeclaration<Node>) {
                            if constexpr (std::is_same_v<Node, std::unique_ptr<ast::FunctionDef>>) {
                                if (ast::isValueBinding(*node)) {
                                    noteConstant(
                                        *node->clauses.front().body.front(), node->location);
                                }
                            }
                            loan.declarations.emplace_back(slot, node.get());
                            items.emplace_back(std::move(node));
                        } else if constexpr (std::is_same_v<Item, ast::TopLevelItem>) {
                            noteConstant(*node, node->location);
                            loan.statements.push_back(
                                {slot, wrapStatement(items, *loan.block, std::move(node)), 0});
                        } else {
                            noteConstant(*node, node->location);
                            if (!moduleBody) {
                                moduleBody = std::make_unique<ast::FunctionDef>();
                                moduleBody->location = loan.block->location;
                                moduleBody->name = "%compiled";
                                moduleBody->clauses.emplace_back();
                            }
                            auto& body = moduleBody->clauses.front().body;
                            loan.statements.push_back({slot, moduleBody.get(), body.size()});
                            body.push_back(std::move(node));
                        }
                    },
                    loan.block->items[slot]);
            }
            if (moduleBody) {
                items.emplace_back(std::move(moduleBody));
            }
            loans.push_back(std::move(loan));
        }
    }

    template <typename Item>
    static auto giveBack(std::vector<Loan<Item>>& loans) -> void {
        for (auto& loan : loans) {
            auto& items = *loan.container;
            const auto holding = [&](const void* node) -> Item* {
                for (auto& item : items) {
                    if (ast::heldNode(item) == node) {
                        return &item;
                    }
                }
                return nullptr;
            };
            for (const auto& [slot, node] : loan.declarations) {
                if (auto* item = holding(node)) {
                    std::visit(
                        [&](auto& lent) {
                            using Node = std::decay_t<decltype(lent)>;
                            if constexpr (isDeclaration<Node>) {
                                loan.block->items[slot] = std::move(lent);
                            }
                        },
                        *item);
                }
            }
            std::vector<const void*> wrappers;
            for (const auto& statement : loan.statements) {
                if (auto* wrapper = holding(statement.wrapper)) {
                    loan.block->items[statement.slot] =
                        std::move(statementOf(*wrapper, statement.position));
                    wrappers.push_back(statement.wrapper);
                }
            }
            std::erase_if(items, [&](const Item& item) {
                const auto* node = ast::heldNode(item);
                return node == nullptr ||
                       std::find(wrappers.begin(), wrappers.end(), node) != wrappers.end();
            });
        }
        loans.clear();
    }

    std::vector<Loan<ast::TopLevelItem>> m_topLevel;
    std::vector<Loan<ast::ModuleItem>> m_modules;
    std::vector<Span> m_constants;
};

} // namespace

auto checkCompileTime(
    ast::Program& program,
    const semantic::ImportedInterfaces* interfaces,
    std::vector<ast::TopLevelItem> modules) -> std::unique_ptr<CheckedProgram> {
    Lender lender;
    lender.lend(program.items);
    const auto lent = static_cast<std::ptrdiff_t>(modules.size());
    // Ahead of the program, as a build merges them.
    program.items.insert(
        program.items.begin(), std::make_move_iterator(modules.begin()),
        std::make_move_iterator(modules.end()));
    auto checked = checkSilently(program, interfaces);
    program.items.erase(program.items.begin(), program.items.begin() + lent);
    for (const auto& diagnostic : checked->analyzer->diagnostics()) {
        if (diagnostic.level == semantic::Diagnostic::Level::Error &&
            !allowedAtCompileTime(diagnostic.code) &&
            std::ranges::any_of(lender.constants(), [&](const Span& span) {
                return span.holds(diagnostic.location);
            })) {
            checked->constantErrors.push_back(diagnostic);
        }
    }
    return checked;
}

auto readAsWritten(ast::Program& program) -> void {
    Lender lender;
    lender.lend(program.items);
    lender.keep();
}

auto checkSilently(const ast::Program& program, const semantic::ImportedInterfaces* interfaces)
    -> std::unique_ptr<CheckedProgram> {
    auto checked = std::make_unique<CheckedProgram>();
    checked->analyzer = std::make_unique<semantic::Analyzer>(interfaces);
    checked->analyzer->analyze(program);
    checked->program = std::make_unique<Program>(program, *checked->analyzer);
    return checked;
}

} // namespace kex::hir
