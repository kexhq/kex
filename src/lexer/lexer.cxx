#include "lexer.hxx"
#include "../common/raw_string_margin.hxx"
#include "../common/unicode_category.hxx"
#include "../common/utf8.hxx"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <mutex>
#include <gmpxx.h>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace kex {

namespace {
std::mutex lexTallyMutex;
// Each file's largest scan. A file is scanned whole, but pieces of it (a type
// annotation) are scanned again under its name, and a file can be scanned
// more than once; the largest scan is the file itself. Filenames are
// interned, so a view stays valid.
std::unordered_map<std::string_view, std::size_t> lexTallyFiles;

auto noteLexed(std::string_view filename, std::size_t tokens) -> void {
    const std::lock_guard lock(lexTallyMutex);
    auto& largest = lexTallyFiles[filename];
    largest = std::max(largest, tokens);
}
} // namespace

auto lexTally() -> LexTally {
    const std::lock_guard lock(lexTallyMutex);
    LexTally tally;
    tally.files = lexTallyFiles.size();
    for (const auto& [file, tokens] : lexTallyFiles) {
        tally.tokens += tokens;
    }
    return tally;
}

static const std::unordered_map<std::string, TokenType> keywords = {
    {"after", TokenType::After},
    {"break", TokenType::Break},
    {"capability", TokenType::Capability},
    {"compiled", TokenType::Compiled},
    {"do", TokenType::Do},
    {"elif", TokenType::Elif},
    {"else", TokenType::Else},
    {"end", TokenType::End},
    {"export", TokenType::Export},
    {"false", TokenType::False},
    {"final", TokenType::Final},
    {"foul", TokenType::Foul},
    {"if", TokenType::If},
    {"let", TokenType::Let},
    {"loop", TokenType::Loop},
    {"main", TokenType::Main},
    {"make", TokenType::Make},
    {"match", TokenType::Match},
    {"module", TokenType::Module},
    {"next", TokenType::Next},
    {"private", TokenType::Private},
    {"public", TokenType::Public},
    {"receive", TokenType::Receive},
    {"record", TokenType::Record},
    {"rescue", TokenType::Rescue},
    {"return", TokenType::Return},
    {"serving", TokenType::Serving},
    {"slot", TokenType::Slot},
    {"spawn", TokenType::Spawn},
    {"then", TokenType::Then},
    {"this", TokenType::This},
    {"timeout", TokenType::Timeout},
    {"trait", TokenType::Trait},
    {"true", TokenType::True},
    {"try", TokenType::Try},
    {"trying", TokenType::Trying},
    {"type", TokenType::Type},
    {"using", TokenType::Using},
    {"var", TokenType::Var},
    {"when", TokenType::When},
    {"while", TokenType::While},
    {"with", TokenType::With},
};

auto isKeywordToken(TokenType type) -> bool {
    for (const auto& [spelling, keywordType] : keywords) {
        if (keywordType == type) {
            return true;
        }
    }
    return false;
}

// Every SourceLocation keeps a `string_view` of the file name, and an AST
// routinely outlives the string its caller passed in — the prelude's most of
// all, parsed from a local `std::string` that is gone long before a prelude
// location is ever printed. Reading one then produced garbage instead of a
// path: `Internal error: !\xef\xbf\xbd.$\xef\xbf\xbdh1` for
// `(1..5).count`, whose error is raised inside `enumerable.kex`.
//
// Interning the name for the process lifetime makes every location printable.
// The set is node-based, so the views stay valid as it grows.
auto internFilename(std::string_view filename) -> std::string_view {
    static std::unordered_set<std::string> pool;
    return *pool.emplace(filename).first;
}

Lexer::Lexer(std::string source, std::string_view filename)
    : m_source(std::move(source)),
      m_filename(internFilename(filename)),
      m_invalidUtf8(utf8::invalidOffset(m_source)) {}

// Can a token of this type END an expression? If so, a following `%` is the
// modulo operator; otherwise `%name` is a splice. Without this, `x %y` lexes
// the operand as a SpliceIdent and unspaced modulo fails to parse.
static auto canEndExpression(TokenType type) -> bool {
    switch (type) {
        case TokenType::LowerIdent:
        case TokenType::UpperIdent:
        case TokenType::Integer:
        case TokenType::Float:
        case TokenType::String:
        case TokenType::RawString:
        case TokenType::InterpolatedRawString:
        case TokenType::Char:
        case TokenType::Atom:
        case TokenType::RParen:
        case TokenType::RBracket:
        case TokenType::RBrace:
        case TokenType::End:
        case TokenType::True:
        case TokenType::False:
        case TokenType::This: return true;
        default: return false;
    }
}

auto Lexer::nextToken() -> Token {
    Token token = scanToken();
    // A literal, comment or name with bytes that are not text: a String is
    // always UTF-8, and one read from here was not (kexhq/kex#1399).
    if (m_invalidUtf8 && token.type != TokenType::Error &&
        static_cast<std::size_t>(m_pos) > *m_invalidUtf8) {
        token = invalidUtf8Token(*m_invalidUtf8);
    }
    m_prevType = token.type;
    return token;
}

auto Lexer::invalidUtf8Token(std::size_t offset) const -> Token {
    const auto before = std::string_view(m_source).substr(0, offset);
    const auto lineStart = before.rfind('\n');
    const auto line = 1 + static_cast<int>(std::ranges::count(before, '\n'));
    const auto column =
        1 + static_cast<int>(lineStart == std::string_view::npos ? offset : offset - lineStart - 1);
    constexpr std::string_view kHexDigits = "0123456789ABCDEF";
    const auto byte = static_cast<unsigned char>(m_source[offset]);
    diag::Args args{{"byte", std::string{"0x"} + kHexDigits[byte >> 4] + kHexDigits[byte & 0xf]}};
    const auto start = static_cast<int>(offset);
    SourceLocation location{m_filename, line, column};
    location.startOffset = start;
    location.endOffset = start + 1;
    Token token{
        TokenType::Error, diag::render(diag::Code::InvalidUtf8Source, args), location, start,
        start + 1};
    token.errorCode = diag::Code::InvalidUtf8Source;
    token.errorArgs = std::move(args);

    return token;
}

auto Lexer::scanToken() -> Token {
    skipWhitespace();

    if (atEnd()) {
        return makeToken(TokenType::Eof);
    }

    m_tokenStartLine = m_line;
    m_tokenStartColumn = m_column;
    m_tokenStartOffset = m_pos;

    char c = advance();

    if (isLowerAlpha(c) || c == '_') {
        return lexIdentifier();
    }
    if (isUpperAlpha(c)) {
        std::string ident(1, c);
        consumeIdentRest(ident);
        return makeToken(TokenType::UpperIdent, ident);
    }
    // A name written in another script. Kex tells values from types by the
    // case of the first letter, and Unicode has that for the scripts that
    // make the distinction: `α` is a value, `Α` a type. A script without
    // case (Chinese, Arabic, …) has no uppercase form, so its names read as
    // values — the useful default, since types are the rarer declaration.
    if (static_cast<unsigned char>(c) >= 0x80) {
        int width = 1;
        const auto codepoint = identCodepointAt(m_pos - 1, width);
        if (utf8::categories::inRanges(utf8::categories::letterRanges, codepoint)) {
            std::string ident(1, c);
            for (int i = 1; i < width && !atEnd(); ++i) {
                ident += advance();
            }
            consumeIdentRest(ident);
            const bool upper = utf8::categories::inRanges(utf8::categories::upperRanges, codepoint);
            return makeToken(upper ? TokenType::UpperIdent : TokenType::LowerIdent, ident);
        }
    }
    if (isDigit(c)) {
        return lexNumber();
    }

    switch (c) {
        // Inside parens, newlines are insignificant whitespace — this is
        // what lets multiline conditions like `if (a\n && b)` work without
        // a continuation marker.
        case '\n':
            if (m_parenDepth > 0) {
                return nextToken();
            }
            return makeToken(TokenType::Newline);

        case '(': m_parenDepth++; return makeToken(TokenType::LParen);
        case ')':
            if (m_parenDepth > 0) {
                m_parenDepth--;
            }
            return makeToken(TokenType::RParen);
        case '{': return makeToken(TokenType::LBrace);
        case '}': return makeToken(TokenType::RBrace);
        case '[': return makeToken(TokenType::LBracket);
        case ']': return makeToken(TokenType::RBracket);
        case ',': return makeToken(TokenType::Comma);
        case '@': return makeToken(TokenType::At);
        case '`': return lexRawString();
        case '?': return makeToken(TokenType::Question);
        case '/':
            if (match('=')) {
                return makeToken(TokenType::SlashEq);
            }
            return makeToken(TokenType::Slash);
        case '*':
            if (match('=')) {
                return makeToken(TokenType::StarEq);
            }
            return makeToken(TokenType::Star);
        case '+':
            if (match('=')) {
                return makeToken(TokenType::PlusEq);
            }
            return makeToken(TokenType::Plus);

        case '-':
            if (match('>')) {
                return makeToken(TokenType::Arrow);
            }
            if (match('=')) {
                return makeToken(TokenType::MinusEq);
            }
            return makeToken(TokenType::Minus);

        case '.':
            if (match('.')) {
                if (match('.')) {
                    return makeToken(TokenType::DotDotDot);
                }
                return makeToken(TokenType::DotDot);
            }
            return makeToken(TokenType::Dot);

        case '=':
            if (match('=')) {
                return makeToken(TokenType::EqEq);
            }
            if (match('>')) {
                return makeToken(TokenType::FatArrow);
            }
            return makeToken(TokenType::Equals);

        case '!':
            if (match('=')) {
                return makeToken(TokenType::NotEq);
            }
            return makeToken(TokenType::Bang);

        case '<':
            if (match('=')) {
                return makeToken(TokenType::LessEq);
            }
            return makeToken(TokenType::LessThan);

        case '>':
            if (match('=')) {
                return makeToken(TokenType::GreaterEq);
            }
            return makeToken(TokenType::GreaterThan);

        case '|':
            if (match('|')) {
                if (match('=')) {
                    return makeToken(TokenType::PipePipeEq);
                }
                return makeToken(TokenType::PipePipe);
            }
            return makeToken(TokenType::Pipe);

        case '&':
            if (match('&')) {
                if (match('=')) {
                    return makeToken(TokenType::AmpAmpEq);
                }
                return makeToken(TokenType::AmpAmp);
            }
            return makeToken(TokenType::Amp);

        case ':':
            if (match(':')) {
                if (match('>')) {
                    return makeToken(TokenType::SlotAnnotation);
                }
                return errorToken(diag::Code::ExpectedSlotAnnotationClose);
            }
            if (match('>')) {
                return makeToken(TokenType::TypeAnnotation);
            }
            if (isLowerAlpha(peek())) {
                return lexAtom();
            }
            // A letter outside ASCII starts one too, unless it is uppercase
            // (`:Φ` is no more an atom than `:Some`): `:árvíz` as `:arviz`.
            if (static_cast<unsigned char>(peek()) >= 0x80) {
                int width = 1;
                if (identContinues(m_pos, width) &&
                    !utf8::categories::inRanges(
                        utf8::categories::upperRanges, identCodepointAt(m_pos, width))) {
                    return lexAtom();
                }
            }
            // `:"a@host.example.com"` — an atom no bare spelling can reach,
            // as in Ruby. Only where an expression can START: after `name`
            // it stays a label colon before a string, so `f(sep:"x")` keeps
            // meaning what it did.
            if (peek() == '"' && !canEndExpression(m_prevType)) {
                return lexQuotedAtom(advance());
            }
            return makeToken(TokenType::Colon);

        case '^': return makeToken(TokenType::Caret);

        case ';': return makeToken(TokenType::Newline);

        case '#':
            if (match('[')) {
                return makeToken(TokenType::HashLBracket);
            }
            skipComment();
            return nextToken();

        case '~': return makeToken(TokenType::Tilde);

        case '%':
            // `%name` is a splice only where an expression could START. After
            // something that can end an expression, `%` is modulo — so `x %y`
            // is `x % y`, not `x` followed by a splice.
            if (isLowerAlpha(peek()) && !canEndExpression(m_prevType)) {
                return lexSpliceIdent();
            }
            if (match('=')) {
                return makeToken(TokenType::PercentEq);
            }
            return makeToken(TokenType::Percent);

        case '"': return lexString();
        case '\'': return lexChar();
        case '$':
            if (peek() == '`') {
                advance();
                return lexRawString(true);
            }
            return errorToken(diag::Code::UnexpectedCharacter, {{"char", "$"}});

        default: return errorToken(diag::Code::UnexpectedCharacter, {{"char", std::string(1, c)}});
    }
}

auto Lexer::tokenizeAll() -> std::vector<Token> {
    std::vector<Token> tokens;
    while (true) {
        auto token = nextToken();
        bool stop = token.type == TokenType::Eof || token.type == TokenType::Error;
        tokens.push_back(token);
        if (stop) {
            break;
        }
    }
    if (tokens.back().type != TokenType::Eof) {
        tokens.push_back(makeToken(TokenType::Eof));
    }
    noteLexed(m_filename, tokens.size());
    return tokens;
}

// Every byte of `source`, divided among the tokens: each token's own spelling
// and the trivia (whitespace, comments, newlines the scanner skipped) between
// the previous token and it. Trailing trivia belongs to Eof. The scanner keeps
// no trivia of its own — it already records where each token starts and ends,
// so the gaps ARE the trivia (kexhq/kex#136). Answers nullopt when the offsets
// cannot account for the source exactly (a token outside it, or two
// overlapping), so a caller never reprints a lossy text.
auto tokenTexts(const std::vector<Token>& tokens, std::string_view source)
    -> std::optional<std::vector<TokenText>> {
    std::vector<TokenText> texts;
    texts.reserve(tokens.size());
    size_t previousEnd = 0;
    for (const auto& token : tokens) {
        // Eof is made after the final skipWhitespace without its own start
        // being recorded, so its offsets are the previous token's. It spans
        // nothing and sits at the end of the source.
        const bool eof = token.type == TokenType::Eof;
        const auto start =
            eof ? static_cast<long long>(source.size()) : static_cast<long long>(token.startOffset);
        const auto end = eof ? start : static_cast<long long>(token.endOffset);
        if (start < static_cast<long long>(previousEnd) || end < start ||
            end > static_cast<long long>(source.size())) {
            return std::nullopt;
        }
        texts.push_back(
            {source.substr(previousEnd, start - previousEnd), source.substr(start, end - start)});
        previousEnd = static_cast<size_t>(end);
    }
    if (previousEnd != source.size()) {
        return std::nullopt;
    }
    return texts;
}

auto Lexer::peek() const -> char {
    if (atEnd()) {
        return '\0';
    }
    return m_source[m_pos];
}

auto Lexer::peekNext() const -> char {
    if (m_pos + 1 >= static_cast<int>(m_source.size())) {
        return '\0';
    }
    return m_source[m_pos + 1];
}

auto Lexer::peekAt(int offset) const -> char {
    if (m_pos + offset >= static_cast<int>(m_source.size())) {
        return '\0';
    }
    return m_source[m_pos + offset];
}

auto Lexer::advance() -> char {
    char c = m_source[m_pos++];
    if (c == '\n') {
        m_line++;
        m_column = 1;
    } else {
        m_column++;
    }
    return c;
}

auto Lexer::atEnd() const -> bool {
    return m_pos >= static_cast<int>(m_source.size());
}

auto Lexer::match(char expected) -> bool {
    if (atEnd() || m_source[m_pos] != expected) {
        return false;
    }
    advance();
    return true;
}

auto Lexer::currentLocation() const -> SourceLocation {
    return SourceLocation{m_filename, m_tokenStartLine, m_tokenStartColumn};
}

auto Lexer::skipWhitespace() -> void {
    while (!atEnd()) {
        char c = peek();
        if (c == ' ' || c == '\t' || c == '\r') {
            advance();
        } else {
            break;
        }
    }
}

auto Lexer::skipComment() -> void {
    while (!atEnd() && peek() != '\n') {
        advance();
    }
}

auto Lexer::lexIdentifier() -> Token {
    std::string ident(1, m_source[m_pos - 1]);

    consumeIdentRest(ident);

    if (!atEnd() && peek() == '?') {
        ident += advance();
    }

    if (ident == "_") {
        return makeToken(TokenType::Underscore, ident);
    }

    auto it = keywords.find(ident);
    if (it != keywords.end()) {
        return makeToken(it->second, ident);
    }

    return makeToken(TokenType::LowerIdent, ident);
}

auto Lexer::lexNumber() -> Token {
    char first = m_source[m_pos - 1];

    // Radix literals are normalized to their decimal spelling here rather than
    // carried through as `0x…`: every consumer downstream (stoll/mpz_class in
    // the evaluator, literal patterns, Core Erlang literal emission) already
    // understands base 10 and nothing else. The original text stays
    // recoverable from the token's source offsets.
    if (first == '0' && (peek() == 'x' || peek() == 'X' || peek() == 'b' || peek() == 'B' ||
                         peek() == 'o' || peek() == 'O')) {
        char marker = static_cast<char>(std::tolower(static_cast<unsigned char>(peek())));
        int base = marker == 'x' ? 16 : marker == 'o' ? 8 : 2;
        advance();
        std::string digits;
        while (!atEnd() && (isHexDigit(peek()) || peek() == '_')) {
            if (peek() == '_') {
                if (digits.empty() || !isHexDigit(peekNext())) {
                    return errorToken(diag::Code::MisplacedDigitSeparator);
                }
                advance();
                continue;
            }
            digits += advance();
        }
        if (digits.empty()) {
            return errorToken(
                marker == 'x'   ? diag::Code::MissingHexadecimalDigits
                : marker == 'o' ? diag::Code::MissingOctalDigits
                                : diag::Code::MissingBinaryDigits);
        }
        // mpz_class rejects out-of-range digits (`0b12`, `0o88`) by throwing.
        try {
            return makeToken(TokenType::Integer, mpz_class(digits, base).get_str());
        } catch (const std::invalid_argument&) {
            return errorToken(
                marker == 'x'   ? diag::Code::InvalidHexadecimalLiteral
                : marker == 'o' ? diag::Code::InvalidOctalLiteral
                                : diag::Code::InvalidBinaryLiteral,
                {{"digits", digits}});
        }
    }

    std::string num(1, first);
    bool isFloat = false;

    // A `_` separates two digits, one at a time: `1__2` and `1_` were read as
    // 12 and 1 (kexhq/kex#1399). Each run below starts on a digit.
    while (!atEnd() && (isDigit(peek()) || peek() == '_')) {
        if (peek() == '_') {
            if (!isDigit(peekNext())) {
                return errorToken(diag::Code::MisplacedDigitSeparator);
            }
            advance();
            continue;
        }
        num += advance();
    }

    if (!atEnd() && peek() == '.' && isDigit(peekNext())) {
        isFloat = true;
        num += advance();
        while (!atEnd() && (isDigit(peek()) || peek() == '_')) {
            if (peek() == '_') {
                if (!isDigit(peekNext())) {
                    return errorToken(diag::Code::MisplacedDigitSeparator);
                }
                advance();
                continue;
            }
            num += advance();
        }
    }

    // Exponent (3e22, 1.5E-4). Only consumed when a well-formed exponent
    // actually follows, so `2.each` and a bare `2e` still lex as a number
    // followed by an identifier. An exponent makes the literal a Float even
    // without a fraction part.
    bool hasExponent =
        (peek() == 'e' || peek() == 'E') &&
        (isDigit(peekNext()) || ((peekNext() == '+' || peekNext() == '-') && isDigit(peekAt(2))));
    if (hasExponent) {
        isFloat = true;
        // Core Erlang (and Erlang) require a fraction part before the
        // exponent, so `3e22` has to become `3.0e22`. Lowercased for the same
        // reason: `3.0E22` is not a valid Erlang float literal.
        if (num.find('.') == std::string::npos) {
            num += ".0";
        }
        num += 'e';
        advance();
        if (peek() == '+' || peek() == '-') {
            num += advance();
        }
        while (!atEnd() && (isDigit(peek()) || peek() == '_')) {
            if (peek() == '_') {
                if (!isDigit(peekNext())) {
                    return errorToken(diag::Code::MisplacedDigitSeparator);
                }
                advance();
                continue;
            }
            num += advance();
        }
    }

    // A Float is always finite, so a literal no double holds (1.0e999) is an
    // error here, before either backend sees it: the walker would fail at run
    // time and erlc rejects it. One that underflows (5.0e-324, 1.0e-999)
    // rounds to a subnormal or zero, as on the BEAM.
    if (isFloat && !std::isfinite(std::strtod(num.c_str(), nullptr))) {
        return errorToken(diag::Code::FloatLiteralOutOfRange, {{"literal", num}});
    }

    return makeToken(isFloat ? TokenType::Float : TokenType::Integer, num);
}

// Strings and chars share one escape set (kexhq/kex#498). Anything else
// after a backslash is an error: it used to stand for the character itself,
// so `"\e"` was an `e` and `"\u{1b}"` the five characters `u{1b}`.
auto Lexer::lexEscape(std::string& out) -> std::optional<EscapeError> {
    if (atEnd()) {
        return EscapeError{diag::Code::UnterminatedEscape};
    }
    const char escaped = advance();
    switch (escaped) {
        case 'n': out += '\n'; return std::nullopt;
        case 'r': out += '\r'; return std::nullopt;
        case 't': out += '\t'; return std::nullopt;
        case 'e': out += '\x1b'; return std::nullopt;
        case '0': out += '\0'; return std::nullopt;
        case '\\':
        case '"':
        case '\'':
        case '$':
        case '`': out += escaped; return std::nullopt;
        case 'x': {
            // One ASCII byte. A higher one would be half a UTF-8 sequence
            // in a String, which is always valid UTF-8.
            std::string digits;
            while (digits.size() < 2 && !atEnd() && isHexDigit(peek())) {
                digits += advance();
            }
            if (digits.size() != 2) {
                return EscapeError{diag::Code::ExpectedHexEscapeDigits};
            }
            const auto value = std::stoi(digits, nullptr, 16);
            if (value > 0x7F) {
                return EscapeError{
                    diag::Code::NonAsciiHexEscape,
                    {{"digits", digits}, {"escape", "\\u{" + digits + "}"}}};
            }
            out += static_cast<char>(value);
            return std::nullopt;
        }
        case 'u': {
            if (atEnd() || peek() != '{') {
                return EscapeError{diag::Code::ExpectedUnicodeEscapeBrace, {{"expected", "'{'"}}};
            }
            advance();
            std::string digits;
            while (!atEnd() && isHexDigit(peek())) {
                digits += advance();
            }
            if (atEnd() || peek() != '}') {
                return EscapeError{
                    diag::Code::UnclosedUnicodeEscape, {{"expected", "'}'"}, {"escape", "'\\u{'"}}};
            }
            advance();
            if (digits.empty() || digits.size() > 6) {
                return EscapeError{diag::Code::UnicodeEscapeDigitCount, {{"escape", "'\\u{...}'"}}};
            }
            const auto cp = static_cast<char32_t>(std::stoul(digits, nullptr, 16));
            if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
                return EscapeError{
                    diag::Code::InvalidUnicodeScalar, {{"escape", "\\u{" + digits + "}"}}};
            }
            out += utf8::encode(cp);
            return std::nullopt;
        }
        default: return EscapeError{diag::Code::UnknownEscape, {{"char", std::string(1, escaped)}}};
    }
}

auto Lexer::lexString() -> Token {
    std::string str;
    std::vector<std::size_t> escapedDollars;
    while (!atEnd() && peek() != '"') {
        if (peek() == '\\') {
            advance();
            // `\$` is a literal dollar even before a `{`; the parser splits
            // interpolations from the unescaped text, so it has to be told.
            if (!atEnd() && peek() == '$') {
                escapedDollars.push_back(str.size());
            }
            if (auto error = lexEscape(str)) {
                return errorToken(error->code, std::move(error->args));
            }
        } else if (peek() == '$' && peekNext() == '{') {
            str += advance(); // $
            str += advance(); // {
            int depth = 1;
            while (!atEnd() && depth > 0) {
                if (peek() == '{') {
                    depth++;
                } else if (peek() == '}') {
                    depth--;
                }
                if (depth > 0) {
                    str += advance();
                } else {
                    str += advance(); // closing }
                }
            }
        } else {
            str += advance();
        }
    }

    if (atEnd()) {
        return errorToken(diag::Code::UnterminatedString);
    }
    advance(); // closing "

    auto token = makeToken(TokenType::String, str);
    token.escapedDollars = std::move(escapedDollars);
    return token;
}

auto Lexer::lexRawString(bool interpolating) -> Token {
    std::string raw;
    enum class HoleMode { Normal, DoubleString, Char, RawString, Comment };
    HoleMode holeMode = HoleMode::Normal;
    int holeDepth = 0;
    while (!atEnd()) {
        if (interpolating && holeDepth > 0) {
            char c = peek();
            if (holeMode == HoleMode::DoubleString) {
                raw += advance();
                if (c == '\\' && !atEnd()) {
                    raw += advance();
                } else if (c == '"') {
                    holeMode = HoleMode::Normal;
                }
                continue;
            }
            if (holeMode == HoleMode::Char) {
                raw += advance();
                if (c == '\\' && !atEnd()) {
                    raw += advance();
                } else if (c == '\'') {
                    holeMode = HoleMode::Normal;
                }
                continue;
            }
            if (holeMode == HoleMode::RawString) {
                raw += advance();
                if (c == '`') {
                    if (!atEnd() && peek() == '`') {
                        raw += advance();
                    } else {
                        holeMode = HoleMode::Normal;
                    }
                }
                continue;
            }
            if (holeMode == HoleMode::Comment) {
                raw += advance();
                if (c == '\n') {
                    holeMode = HoleMode::Normal;
                }
                continue;
            }

            raw += advance();
            if (c == '"') {
                holeMode = HoleMode::DoubleString;
            } else if (c == '\'') {
                holeMode = HoleMode::Char;
            } else if (c == '`') {
                holeMode = HoleMode::RawString;
            } else if (c == '#') {
                holeMode = HoleMode::Comment;
            } else if (c == '{') {
                holeDepth++;
            } else if (c == '}') {
                holeDepth--;
            }
            continue;
        }

        if (interpolating && peek() == '$' && m_pos + 2 < static_cast<int>(m_source.size()) &&
            m_source[m_pos + 1] == '$' && m_source[m_pos + 2] == '{') {
            raw += advance();
            raw += advance();
            raw += advance();
            continue;
        }
        if (interpolating && peek() == '$' && peekNext() == '{') {
            raw += advance();
            raw += advance();
            holeDepth = 1;
            holeMode = HoleMode::Normal;
            continue;
        }
        if (peek() == '`') {
            // A doubled delimiter is one literal backtick. Backslashes never
            // participate in raw-literal escaping.
            if (peekNext() == '`') {
                advance();
                advance();
                raw += '`';
                continue;
            }
            advance(); // closing backtick

            // A literal whose opening delimiter is followed immediately by a
            // newline is block-shaped, and only those are dedented. The
            // amount stripped comes from the content itself — the longest
            // leading-whitespace run shared by every nonblank line — so the
            // literal spells the same bytes wherever it sits in the source,
            // and the closing delimiter's placement is not load-bearing.
            bool blockShaped = raw.starts_with("\n") || raw.starts_with("\r\n");
            if (blockShaped) {
                // The opening newline is syntax. The closing delimiter's own
                // line goes too when it holds nothing else, keeping the
                // newline before it so block literals end in '\n'.
                raw.erase(0, raw.starts_with("\r\n") ? 2 : 1);
                if (auto closingLine = rawStringClosingLineStart(raw)) {
                    raw.erase(*closingLine);
                }

                const auto margin = rawStringMargin(raw);
                std::string dedented;
                size_t lineStart = 0;
                while (lineStart < raw.size()) {
                    auto lineEnd = raw.find('\n', lineStart);
                    bool hasNewline = lineEnd != std::string::npos;
                    if (!hasNewline) {
                        lineEnd = raw.size();
                    }
                    auto line = raw.substr(lineStart, lineEnd - lineStart);

                    auto contentEnd = line.size();
                    if (contentEnd > 0 && line[contentEnd - 1] == '\r') {
                        contentEnd--;
                    }
                    bool blank = std::all_of(line.begin(), line.begin() + contentEnd, [](char c) {
                        return c == ' ' || c == '\t';
                    });
                    if (blank) {
                        // A blank line never participates in the margin, so
                        // it carries no content either: it is emitted empty.
                        if (contentEnd < line.size()) {
                            dedented += '\r';
                        }
                    } else {
                        dedented += line.substr(margin.size());
                    }

                    if (hasNewline) {
                        dedented += '\n';
                    }
                    lineStart = lineEnd + (hasNewline ? 1 : 0);
                }
                raw = std::move(dedented);
            }

            return makeToken(
                interpolating ? TokenType::InterpolatedRawString : TokenType::RawString,
                std::move(raw));
        }
        raw += advance();
    }

    return errorToken(diag::Code::UnterminatedBacktickLiteral);
}

auto Lexer::lexChar() -> Token {
    if (atEnd()) {
        return errorToken(diag::Code::UnterminatedCharLiteral);
    }

    // The token carries the character's UTF-8 BYTES; a Char is one codepoint,
    // so a non-ASCII one is several of them. Taking a single byte here made
    // `'α'` an unterminated literal — the closing quote was still two bytes
    // away — so every char literal outside ASCII was a syntax error.
    std::string c;
    if (peek() == '\\') {
        advance();
        if (auto error = lexEscape(c)) {
            return errorToken(error->code, std::move(error->args));
        }
    } else if (peek() == '\'') {
        return errorToken(diag::Code::EmptyCharLiteral);
    } else {
        c += advance();
        // Continuation bytes (10xxxxxx) belong to the same character.
        while (!atEnd() && (static_cast<unsigned char>(peek()) & 0xC0) == 0x80) {
            c += advance();
        }
    }

    if (atEnd() || peek() != '\'') {
        return errorToken(diag::Code::UnterminatedCharLiteral);
    }
    advance(); // closing '

    return makeToken(TokenType::Char, std::move(c));
}

auto Lexer::lexAtom() -> Token {
    std::string atom;
    // isIdentChar, not lowercase-only: a lowercase-led atom can still hold
    // interior uppercase letters (`:someAtom`), same fix as lexSpliceIdent.
    // The lowercase-lead requirement lives in the caller, so `:Some` never
    // reaches here — that single-UpperIdent atom is a separate path.
    // An interior `@` followed by an identifier character continues the atom,
    // so a short node name is spelled bare: `:b@localhost`. `@` only ever
    // STARTS an `@field` shorthand, so nothing written adjacent to an atom
    // meant anything else. A name with dots still needs `:"a@host.example"`.
    // Its letters are an identifier's, outside ASCII included.
    int width = 1;
    while (!atEnd()) {
        if (identContinues(m_pos, width)) {
            for (int i = 0; i < width && !atEnd(); ++i) {
                atom += advance();
            }
        } else if (peek() == '@' && isIdentChar(peekNext())) {
            atom += advance();
        } else {
            break;
        }
    }
    return makeToken(TokenType::Atom, atom);
}

auto Lexer::lexQuotedAtom(char quote) -> Token {
    std::string atom;
    while (!atEnd() && peek() != quote && peek() != '\n') {
        char c = advance();
        if (c == '\\' && !atEnd()) {
            c = advance();
        }
        atom += c;
    }
    if (atEnd() || peek() != quote) {
        return errorToken(diag::Code::UnterminatedQuotedAtom);
    }
    advance();
    if (atom.empty()) {
        return errorToken(diag::Code::EmptyQuotedAtom);
    }
    return makeToken(TokenType::Atom, atom);
}

auto Lexer::lexSpliceIdent() -> Token {
    std::string ident;
    // isIdentChar, not lowercase-only: a splice names a compile-time variable,
    // and those are camelCase like any other. `%vecName` used to stop at `vec`.
    while (!atEnd() && isIdentChar(peek())) {
        ident += advance();
    }
    return makeToken(TokenType::SpliceIdent, ident);
}

auto Lexer::makeToken(TokenType type) -> Token {
    auto location = currentLocation();
    location.startOffset = m_tokenStartOffset;
    location.endOffset = m_pos;
    return Token{type, "", location, m_tokenStartOffset, m_pos};
}

auto Lexer::makeToken(TokenType type, std::string value) -> Token {
    auto location = currentLocation();
    location.startOffset = m_tokenStartOffset;
    location.endOffset = m_pos;
    return Token{type, std::move(value), location, m_tokenStartOffset, m_pos};
}

auto Lexer::errorToken(diag::Code code, diag::Args args) -> Token {
    auto location = currentLocation();
    location.startOffset = m_tokenStartOffset;
    location.endOffset = m_pos;
    Token token{TokenType::Error, diag::render(code, args), location, m_tokenStartOffset, m_pos};
    token.errorCode = code;
    token.errorArgs = std::move(args);
    return token;
}

auto Lexer::isLowerAlpha(char c) -> bool {
    return c >= 'a' && c <= 'z';
}

auto Lexer::isUpperAlpha(char c) -> bool {
    return c >= 'A' && c <= 'Z';
}

auto Lexer::isAlpha(char c) -> bool {
    return isLowerAlpha(c) || isUpperAlpha(c);
}

auto Lexer::isDigit(char c) -> bool {
    return c >= '0' && c <= '9';
}

auto Lexer::isHexDigit(char c) -> bool {
    return isDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

auto Lexer::isIdentChar(char c) -> bool {
    return isAlpha(c) || isDigit(c) || c == '_';
}

// The codepoint starting at `index`, with the byte width of its sequence. A
// malformed sequence reads as one byte of U+FFFD, which no category accepts —
// the scanner then reports it as an unexpected character instead of looping.
auto Lexer::identCodepointAt(int index, int& width) const -> char32_t {
    std::string_view source(m_source);
    const auto start = static_cast<std::size_t>(index);
    if (start >= source.size()) {
        width = 1;
        return 0xFFFD;
    }
    const auto span = utf8::sequenceLength(source, start);
    width = static_cast<int>(span);
    const auto decoded = utf8::decode(source.substr(start, span));
    return decoded.empty() ? 0xFFFD : decoded.front();
}

// Whether the identifier continues at `index`: ASCII letters, digits and `_`
// as before, plus any letter codepoint. Marks and non-letter symbols stop it,
// so `a→b` stays three tokens.
auto Lexer::identContinues(int index, int& width) const -> bool {
    width = 1;
    if (index >= static_cast<int>(m_source.size())) {
        return false;
    }
    const auto byte = static_cast<unsigned char>(m_source[index]);
    if (byte < 0x80) {
        return isIdentChar(static_cast<char>(byte));
    }
    const auto codepoint = identCodepointAt(index, width);
    return utf8::categories::inRanges(utf8::categories::letterRanges, codepoint);
}

auto Lexer::consumeIdentRest(std::string& ident) -> void {
    int width = 1;
    while (!atEnd() && identContinues(m_pos, width)) {
        for (int i = 0; i < width && !atEnd(); ++i) {
            ident += advance();
        }
    }
}

} // namespace kex
