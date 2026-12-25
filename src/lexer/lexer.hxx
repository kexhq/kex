#pragma once

#include "token.hxx"
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kex {

// One token's share of the source: the trivia before it (whitespace, comments,
// newlines the scanner skipped) and its own spelling, both as written. Views
// into the source the tokens were scanned from.
struct TokenText {
    std::string_view trivia;
    std::string_view raw;
};

// Divides `source` among `tokens` so that concatenating every token's trivia
// and raw text reproduces it byte for byte; trailing trivia belongs to Eof.
// nullopt when the tokens' offsets cannot account for the source exactly
// (kexhq/kex#136).
auto tokenTexts(const std::vector<Token>& tokens, std::string_view source)
    -> std::optional<std::vector<TokenText>>;

// True for a token type a keyword spells — the parser uses it to say
// "`compiled` is reserved" instead of "unexpected token" when a program
// tries to name something with one.
auto isKeywordToken(TokenType type) -> bool;

// +filename+ kept for the life of the process, so a location can view it.
auto internFilename(std::string_view filename) -> std::string_view;

// How much every Lexer in this process has scanned: tokens, and the distinct
// files they came from.
struct LexTally {
    std::size_t tokens = 0;
    std::size_t files = 0;
};
auto lexTally() -> LexTally;

class Lexer {
public:
    explicit Lexer(std::string source, std::string_view filename = "<stdin>");

    auto nextToken() -> Token;
    auto tokenizeAll() -> std::vector<Token>;

private:
    // The actual scanner. `nextToken` wraps it to record m_prevType, which the
    // `%` disambiguation below depends on.
    auto scanToken() -> Token;

    auto peek() const -> char;
    auto peekNext() const -> char;
    auto peekAt(int offset) const -> char;
    auto advance() -> char;
    auto atEnd() const -> bool;
    auto match(char expected) -> bool;
    auto currentLocation() const -> SourceLocation;

    auto skipWhitespace() -> void;
    auto skipComment() -> void;

    auto lexIdentifier() -> Token;
    auto lexNumber() -> Token;
    auto lexString() -> Token;
    auto lexRawString(bool interpolating = false) -> Token;
    auto lexChar() -> Token;
    // After a backslash in a string or char literal: appends the escaped
    // character's UTF-8 bytes to `out`, or returns the error to report.
    struct EscapeError {
        diag::Code code;
        diag::Args args = {};
    };
    auto lexEscape(std::string& out) -> std::optional<EscapeError>;
    auto lexAtom() -> Token;
    auto lexQuotedAtom(char quote) -> Token;
    auto lexSpliceIdent() -> Token;

    auto makeToken(TokenType type) -> Token;
    auto makeToken(TokenType type, std::string value) -> Token;
    auto errorToken(diag::Code code, diag::Args args = {}) -> Token;
    // The error for the first byte of the source that is not UTF-8, at it.
    auto invalidUtf8Token(std::size_t offset) const -> Token;

    static auto isLowerAlpha(char c) -> bool;
    static auto isUpperAlpha(char c) -> bool;
    static auto isAlpha(char c) -> bool;
    static auto isDigit(char c) -> bool;
    static auto isHexDigit(char c) -> bool;
    static auto isIdentChar(char c) -> bool;
    // A letter beyond ASCII: `α` is as good a name as `a`. Reported in
    // codepoints, not bytes, so the scanner can consume the whole character.
    auto identCodepointAt(int index, int& width) const -> char32_t;
    auto identContinues(int index, int& width) const -> bool;
    auto consumeIdentRest(std::string& ident) -> void;

    std::string m_source;
    std::string_view m_filename;
    int m_pos = 0;
    int m_line = 1;
    int m_column = 1;
    int m_tokenStartLine = 1;
    int m_tokenStartColumn = 1;
    int m_tokenStartOffset = 0;
    int m_parenDepth = 0;
    // Previous significant token, used to tell `%` (modulo) from `%name`
    // (splice). Starts as Newline so a `%name` opening a file is a splice.
    TokenType m_prevType = TokenType::Newline;
    // Where the source stops being UTF-8, if it does: the token that reaches
    // it, or the trivia before one, is refused (kexhq/kex#1399).
    std::optional<std::size_t> m_invalidUtf8;
};

} // namespace kex
