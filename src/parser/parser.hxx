#pragma once

#include "../ast/ast.hxx"
#include "../common/diagnostic_codes.hxx"
#include <string>
#include <typeinfo>
#include <unordered_map>
#include <variant>
#include <vector>

namespace kex {

struct ParseDiagnostic {
    SourceLocation location;
    std::string message;
    // The kind of problem and its template's values (kexhq/kex#656).
    diag::Code code = diag::Code::None;
    diag::Args args = {};
};

class Parser {
public:
    explicit Parser(std::vector<Token> tokens, std::string_view filename = "<stdin>");

    auto parseProgram() -> ast::Program;
    auto parseExpr() -> ast::ExprPtr;
    // parseExpr without its trailing `if`, so that the condition in
    // `total = total + 1 if ready?` guards the assignment rather than the
    // value being assigned.
    auto parseExprWithoutGuard() -> ast::ExprPtr;
    // Public alongside parseExpr for the same reason: a caller parsing a
    // standalone fragment (kexhq/kex#171's template lowering parses a
    // `params:` frontmatter entry's `: Type` half) needs an entry point
    // that isn't the whole program.
    auto parseTypeExpr() -> ast::TypeExprPtr;
    auto parseTypeBounds(
        std::vector<std::pair<std::string, ast::TypeName>>& into,
        std::vector<SourceLocation>& traitLocations) -> void;
    auto diagnostics() const -> const std::vector<ParseDiagnostic>&;

    // Every node the parser completed, as its kind and byte span, in the order
    // completed: the skeleton `ast::buildSyntaxTree` nests into a lossless
    // syntax tree (kexhq/kex#136). A fragment a nested parser handles, such as
    // an interpolation's `${...}`, records into that parser instead, so it
    // stays inside the string token that contains it.
    struct SyntaxSpan {
        // The node's C++ type, named only when asked (kind): demangling it
        // for every node the parser completes cost every build a share of
        // its parse time, for a tree only `--emit-syntax` prints.
        const std::type_info* type = nullptr;
        auto kind() const -> std::string {
            return syntaxKindName(*type);
        }
        int startOffset = -1;
        int endOffset = -1;
    };
    auto syntaxSpans() const -> const std::vector<SyntaxSpan>& {
        return m_syntaxSpans;
    }

private:
    // Token navigation
    auto peek() const -> const Token&;
    auto peekNext() const -> const Token&;
    auto peekAt(int offset) const -> const Token&;
    auto toArgumentIsValue() const -> bool;
    auto atConversionTarget() const -> bool;
    auto parseConversionTarget(ast::TypeExprPtr& targetType) -> ast::ExprPtr;
    auto advance() -> const Token&;
    auto atEnd() const -> bool;
    auto check(TokenType type) const -> bool;
    auto match(TokenType type) -> bool;
    // The next token if it is `type`; otherwise the diagnostic `code`, its
    // `{found}` slot filled with the token there (kexhq/kex#656).
    auto expect(TokenType type, diag::Code code, diag::Args args = {}) -> const Token&;
    auto skipNewlines() -> void;
    auto currentLocation() const -> SourceLocation;
    template <typename T>
    auto complete(std::unique_ptr<T> node) const -> std::unique_ptr<T> {
        if (node && m_pos > 0) {
            node->location.endOffset = m_tokens[m_pos - 1].endOffset;
        }
        if (node) {
            m_syntaxSpans.push_back(
                {&syntaxKindOf(*node), node->location.startOffset, node->location.endOffset});
        }
        return node;
    }
    // A node's syntax kind: its type's name, or — for the variant-shaped
    // Expr, Pattern and TypeExpr — the name of the alternative it holds.
    template <typename T>
    static auto syntaxKindOf(const T& node) -> const std::type_info& {
        if constexpr (requires { node.kind.valueless_by_exception(); }) {
            return std::visit(
                [](const auto& alternative) -> const std::type_info& {
                    return typeid(alternative);
                },
                node.kind);
        }
        return typeid(node);
    }
    static auto syntaxKindName(const std::type_info& type) -> std::string;
    mutable std::vector<SyntaxSpan> m_syntaxSpans;

    // Top-level
    auto parseTopLevelItem() -> ast::TopLevelItem;
    auto parseModuleDef(bool allowStandalone = false, const std::string& parentModule = "")
        -> std::unique_ptr<ast::ModuleDef>;
    auto parseTypeDef() -> std::unique_ptr<ast::TypeDef>;
    auto parseRecordDef() -> std::unique_ptr<ast::RecordDef>;
    auto parseRecordBody(ast::RecordDef& into) -> void;
    auto parseTraitDef() -> std::unique_ptr<ast::TraitDef>;
    // The kind of each parameter written without holes, from how the trait's
    // signatures apply it: `trait Functor<F>` with `map : F<A> -> ...` is
    // `Functor<F<_>>`.
    auto inferTraitParamKinds(ast::TraitDef& def) -> void;
    auto parseMakeDef() -> std::unique_ptr<ast::MakeDef>;
    auto parseServingDef() -> std::unique_ptr<ast::MakeDef>;
    // The two halves of a `make` that `make %name` generation reuses: it has a
    // spliced name where parseMakeDef has a target type, but everything after
    // is identical, and must stay identical.
    auto parseMakeImplements(ast::MakeDef& into) -> void;
    auto parseMakeBody(ast::MakeDef& into, bool allowDrivers = false) -> void;
    auto isMakeDriverAhead() -> bool;
    auto parseFunctionDef(bool isFoul = false) -> std::unique_ptr<ast::FunctionDef>;
    // `async slot` ahead, in a `serving` body.
    auto asyncSlotAhead() const -> bool;
    // A `starting` or `stopping` hook ahead, in a `serving` body: the name and
    // then its parameters or its body.
    auto servingHookAhead() const -> ast::ServingHook;
    auto parseCompiledBlock() -> std::unique_ptr<ast::CompiledBlock>;
    auto parseUsingBlock() -> std::unique_ptr<ast::UsingBlock>;
    auto parseModuleUsingBlock() -> std::unique_ptr<ast::UsingBlock>;
    auto parseExportDecl() -> std::unique_ptr<ast::ExportDecl>;
    auto parseUsingOptions(
        std::optional<std::string>& alias,
        std::vector<std::string>& onlyNames,
        std::vector<std::string>& exceptNames) -> void;
    auto parseMainBlock() -> std::unique_ptr<ast::MainBlock>;
    auto parsePragma() -> std::unique_ptr<ast::Pragma>;
    // `serving`: a block inside a `serving` declaration, which also holds slots.
    auto parseVisibilityBlock(bool serving = false) -> std::unique_ptr<ast::VisibilityBlock>;

    // Disambiguates `let` at a declaration-list position (top level, module
    // body, make body, visibility block — anywhere a bare `let` could mean
    // either a function definition or a plain value binding to a non-
    // callable value). Assumes the current token is `Let`. Mirrors
    // parseLetExpr's identical check for body-statement position.
    auto isLetFunctionDefAhead() -> bool;
    auto parseSpliceName() -> ast::ExprPtr;

    // Functions
    auto parseFunctionClause() -> ast::FunctionClause;
    // Whether it skipped one.
    auto skipClauseGuard() -> bool;
    auto parseParams() -> std::vector<ast::Param>;
    auto parseParam() -> ast::Param;
    auto parseTypeAnnotation() -> std::unique_ptr<ast::TypeAnnotation>;
    static auto isOverloadableOperator(TokenType type) -> bool;

    // Type expressions
    auto parseTypeOr() -> ast::TypeExprPtr;
    auto parseTypeUnion() -> ast::TypeExprPtr;
    auto parseTypeFunction() -> ast::TypeExprPtr;
    auto parseTypeIntersection() -> ast::TypeExprPtr;
    auto parseTypePostfix() -> ast::TypeExprPtr;
    auto parseTypePrimary() -> ast::TypeExprPtr;
    auto parseTypeName() -> ast::TypeName;

    // Expressions
    auto parseAssignment() -> ast::ExprPtr;
    auto parseOr() -> ast::ExprPtr;
    auto parseAnd() -> ast::ExprPtr;
    auto parseEquality() -> ast::ExprPtr;
    auto parseComparison() -> ast::ExprPtr;
    auto parseRange() -> ast::ExprPtr;
    auto parseAddition() -> ast::ExprPtr;
    auto parseMultiplication() -> ast::ExprPtr;
    auto parseUnary() -> ast::ExprPtr;
    auto parseNegation() -> ast::ExprPtr;
    auto parsePower() -> ast::ExprPtr;
    auto parsePowerTail(ast::ExprPtr left) -> ast::ExprPtr;
    auto parsePostfix() -> ast::ExprPtr;
    auto parsePostfixTail(ast::ExprPtr expr) -> ast::ExprPtr;
    auto parsePrimary() -> ast::ExprPtr;

    // Specific expressions
    auto parseIfExpr() -> ast::ExprPtr;
    auto parseMatchExpr() -> ast::ExprPtr;
    auto parseReceiveExpr() -> ast::ExprPtr;
    auto parseLoopExpr() -> ast::ExprPtr;
    auto parseWhileExpr() -> ast::ExprPtr;
    auto parseLetExpr() -> ast::ExprPtr;
    auto parseVarExpr() -> ast::ExprPtr;
    auto parseReturnExpr() -> ast::ExprPtr;
    auto parseSpawnExpr() -> ast::ExprPtr;
    auto parseWithExpr() -> ast::ExprPtr;
    auto parseLambda() -> ast::ExprPtr;
    auto parseBlockParams(std::vector<ast::ExprPtr>& body) -> std::vector<ast::LambdaParam>;
    auto parseShorthandLambda() -> ast::ExprPtr;
    auto parseCurryExpr() -> ast::ExprPtr;
    auto parseListExpr() -> ast::ExprPtr;
    auto parseSpreadableExpr() -> ast::ExprPtr;
    auto parseMapOrBlock() -> ast::ExprPtr;
    auto parseTupleOrGrouped() -> ast::ExprPtr;
    auto parseTryingExpr() -> ast::ExprPtr;
    auto parseRescueBlock() -> ast::RescueBlock;

    // Patterns
    auto parsePattern() -> ast::PatternPtr;
    auto parsePatternPrimary() -> ast::PatternPtr;
    // A pattern, and in a match arm's patterns `name : Type` after it: a type
    // alternative, nested in a tuple or a constructor's arguments as at the
    // top (kexhq/kex#1171). Anywhere else `:` is no part of a pattern.
    auto parseArmPattern() -> ast::PatternPtr;
    // Record/map pattern field list; `{` already consumed, consumes through `}`.
    auto parseRecordPatternFields() -> std::vector<ast::FieldPattern>;

    // Helpers
    // Splits an interpolating literal body into its literal segments and the
    // expressions between them. `dollarBraceEscape` selects the escape
    // convention: backtick bodies spell a literal `${` as `$${`, while a
    // double-quoted string uses `\$` for that and needs `$${x}` to stay a
    // literal `$` in front of an interpolation.
    auto parseInterpolatedBody(
        const Token& token,
        std::vector<std::string>& parts,
        std::vector<ast::ExprPtr>& values,
        bool dollarBraceEscape) -> void;
    auto parseMatchClause() -> ast::MatchClause;
    auto parseMatchClauseBody() -> ast::ExprPtr;
    auto isAtExprStart() const -> bool;
    auto hasDoBeforeNewline() const -> bool;
    // A value right after a call written without parentheses, on its line.
    auto refuseBareArguments(const std::string& name) -> void;
    // Error handling and recovery
    // Rejects a single uppercase letter as a declaration name: those are
    // type parameters. `code` is the diagnostic for the construct being named.
    auto rejectSingleLetterTypeName(const std::string& name, diag::Code code) -> void;
    // A keyword where a name belongs: says which word is reserved instead of
    // reporting an unexpected token, which sends the reader hunting the line
    // for a syntax slip that is not there.
    // `code` is the diagnostic for the construct being named.
    auto rejectReservedName(diag::Code code) -> void;
    // Same, for a `let` whose binding name is a keyword — the pattern parser
    // would otherwise report only "Expected pattern". No-op unless the token
    // after `let` is a keyword in an unambiguous name position.
    auto rejectReservedBindingName() -> void;
    // At `if` after `return`: the if expression (`then`, or a deeper-indented
    // body) rather than the value-less `return if COND` guard (#332).
    auto isReturnIfExpressionAhead(int returnColumn) const -> bool;
    // A diagnostic of a registered kind at the current token. When that token
    // is a lexer error, the lexer's diagnostic is reported instead.
    [[noreturn]] auto error(diag::Code code, diag::Args args = {}) -> void;
    // The same, recorded without abandoning the parse.
    auto report(diag::Code code, SourceLocation location, diag::Args args = {}) -> void;
    // The token at the cursor as a diagnostic shows it: `identifier [foo]`.
    auto foundText() const -> std::string;
    auto syncToTopLevel() -> void;
    auto syncToStatement() -> void;
    // After a `let` or `var` value: its line ends there (or its construct closes).
    auto endBindingValue() -> void;

    std::vector<Token> m_tokens;
    std::string_view m_filename;
    int m_pos = 0;
    bool m_noDoBlocks = false;
    std::vector<ast::TopLevelItem> m_deferredTopLevelItems;
    // The line of this file's explicit `main`, once one is parsed: a second
    // one is an error (a program has one `main`).
    int m_mainLine = 0;
    bool m_noThenExpr = false;      // suppress `then` as ternary inside if-conditions
    bool m_inTypeSignature = false; // `name : T`: `->` may lead the next line
    bool m_inMatchArm = false;      // reading a match arm's patterns: `x : T` tests
    // Set by a make body for the member it is about to parse: any keyword may
    // name it, since it is only reached after `.` (kexhq/kex#508).
    bool m_makeMemberName = false;
    // Set by a `serving` body for the member it is about to parse: `async slot`,
    // `starting` and `stopping` are read as its forms only there.
    bool m_servingMember = false;
    std::vector<ParseDiagnostic> m_diagnostics;
    // How deep the expression, type or pattern being parsed is: the parser
    // and every pass after it recurse once per level, so past kMaxNesting the
    // program is refused rather than overflowing a stack (kexhq/kex#709). Low
    // enough for a debug or sanitizer build, whose frames are larger: those
    // overflowed near 400 levels.
    int m_nesting = 0;
    // Numbers the hidden parameter each tuple block parameter becomes.
    int m_tupleParams = 0;
    static constexpr int kMaxNesting = 256;
    // How deep each operator node and each chain of calls built so far is: `a + b
    // + c` and `a.b.c` are trees as deep as they are long, though parsing them
    // does not recurse.
    std::unordered_map<const ast::Expr*, int> m_chainDepth;
    auto chainDepth(const ast::ExprPtr& expr) const -> int;
    // Refuses a tree `depth` levels deep where it does not fit in kMaxNesting.
    auto checkDepth(int depth) -> void;
    // The most arguments a BEAM function takes.
    static constexpr std::size_t kMaxParams = 255;
    // The longest atom a module's BEAM name (`Kex.` and its path) may be:
    // it is a file name too, `<atom>.beam`, and one is at most 255 bytes.
    static constexpr std::size_t kMaxModuleAtom = 250;
    struct NestingGuard {
        Parser& parser;
        explicit NestingGuard(Parser& owner);
        ~NestingGuard();
        NestingGuard(const NestingGuard&) = delete;
        auto operator=(const NestingGuard&) -> NestingGuard& = delete;
    };
    // `left op right`, refused when the tree it makes is too deep.
    auto binaryNode(ast::ExprPtr left, TokenType op, ast::ExprPtr right, SourceLocation location)
        -> ast::ExprPtr;
};

} // namespace kex
