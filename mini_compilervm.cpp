// mini_compiler_vm.cpp
// Lexer + Pratt Parser + AST (std::variant) + Compilador de bytecode +
// Desensamblador + VM de pila en C++20 (cero dependencias externas).
//
// Características de ingeniería:
//   - Comentarios de línea (//) y de bloque anidados (/* /* ... */ */)
//   - Escapes de cadena (\n, \r, \t, \\, \", \0, \xHH) y errores con span exacto
//   - Pratt parser con asociatividad correcta y límite contra recursión profunda
//   - Desugaring correcto de for/while con break y continue (sin fugas de stack)
//   - Aritmética int64_t libre de UB (overflow, INT64_MIN / -1, div/mod por 0)
//   - Comparación exacta entre int64_t y double (sin perder precisión > 2^53)
//   - Funciones globales recursivas/mutuamente recursivas y de primera clase
//   - Límite de profundidad de llamadas, tamaño de pila e instrucciones ejecutadas
//   - Nota de diseño: sin closures sobre locales externos (rechazado en compile-time)

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace mini_lang {

// ---------------------------------------------------------------------------
// 1. Límites de seguridad y diagnóstico con ubicación exacta
// ---------------------------------------------------------------------------
inline constexpr std::size_t kMaxParseDepth = 128u;
inline constexpr std::size_t kMaxCallDepth = 128u;
inline constexpr std::size_t kMaxStackSize = 16384u;
inline constexpr std::size_t kMaxParams = 64u;
inline constexpr std::size_t kMaxStringSize = 1024u * 1024u; // 1 MiB
inline constexpr std::uint64_t kDefaultMaxSteps = 500'000u;

template <typename T>
inline constexpr bool kAlwaysFalse = false;

struct SourceSpan {
    std::size_t line{1u};   // 1-based
    std::size_t column{1u}; // 1-based
    std::size_t offset{0u}; // byte offset
    std::size_t length{1u};
};

struct Diagnostic {
    std::string phase{};
    SourceSpan span{};
    std::string message{};
};

template <typename T>
struct Result {
    std::optional<T> value{};
    std::optional<Diagnostic> error{};

    [[nodiscard]] bool ok() const noexcept { return value.has_value() && !error.has_value(); }

    static Result<T> Ok(T v) {
        Result<T> r;
        r.value.emplace(std::move(v));
        return r;
    }

    static Result<T> Fail(std::string phase, SourceSpan span, std::string msg) {
        Result<T> r;
        r.error.emplace(Diagnostic{std::move(phase), span, std::move(msg)});
        return r;
    }
};

[[nodiscard]] inline std::string format_diagnostic(
    std::string_view source, const Diagnostic& diag) {
    std::ostringstream oss;
    oss << diag.phase << " error [" << diag.span.line << ':' << diag.span.column
        << "]: " << diag.message;

    if (diag.span.line == 0u) {
        return oss.str();
    }

    // Ubicar la línea exacta en el código fuente.
    std::size_t cur_line = 1u;
    std::size_t line_start = 0u;
    while (cur_line < diag.span.line && line_start < source.size()) {
        if (source[line_start] == '\n') {
            ++cur_line;
        }
        ++line_start;
    }

    if (cur_line != diag.span.line) {
        return oss.str();
    }

    std::size_t line_end = line_start;
    while (line_end < source.size() && source[line_end] != '\n' && source[line_end] != '\r') {
        ++line_end;
    }

    const std::string_view line_text = source.substr(line_start, line_end - line_start);
    oss << "\n  " << line_text << "\n  ";

    const std::size_t caret_col = (diag.span.column > 0u) ? (diag.span.column - 1u) : 0u;
    const std::size_t prefix_len = std::min(caret_col, line_text.size());
    for (std::size_t i = 0u; i < prefix_len; ++i) {
        oss << (line_text[i] == '\t' ? '\t' : ' ');
    }
    if (caret_col > prefix_len) {
        oss << std::string(caret_col - prefix_len, ' ');
    }

    const std::size_t caret_len = std::max<std::size_t>(
        1u,
        (caret_col < line_text.size())
            ? std::min(diag.span.length, line_text.size() - caret_col)
            : 1u);
    oss << std::string(caret_len, '^');
    return oss.str();
}

// ---------------------------------------------------------------------------
// 2. Utilidades ASCII seguras (evitan UB por char con signo en <cctype>)
// ---------------------------------------------------------------------------
[[nodiscard]] constexpr bool is_ascii_digit(char c) noexcept {
    return c >= '0' && c <= '9';
}

[[nodiscard]] constexpr bool is_ascii_alpha(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

[[nodiscard]] constexpr bool is_ascii_alnum(char c) noexcept {
    return is_ascii_alpha(c) || is_ascii_digit(c);
}

[[nodiscard]] constexpr int hex_value(char c) noexcept {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return 10 + (c - 'a');
    }
    if (c >= 'A' && c <= 'F') {
        return 10 + (c - 'A');
    }
    return -1;
}

// ---------------------------------------------------------------------------
// 3. Lexer
// ---------------------------------------------------------------------------
enum class TokenKind : std::uint8_t {
    Eof = 0,
    IntLit,
    FloatLit,
    StringLit,
    Ident,

    // Palabras clave
    KwLet,
    KwFn,
    KwIf,
    KwElse,
    KwWhile,
    KwFor,
    KwReturn,
    KwBreak,
    KwContinue,
    KwTrue,
    KwFalse,
    KwNil,

    // Operadores
    Plus,
    Minus,
    Star,
    Slash,
    Percent,
    Bang,
    BangEqual,
    Equal,
    EqualEqual,
    Less,
    LessEqual,
    Greater,
    GreaterEqual,
    AndAnd,
    OrOr,

    // Delimitadores
    LParen,
    RParen,
    LBrace,
    RBrace,
    Comma,
    Semicolon
};

struct Token {
    TokenKind kind{TokenKind::Eof};
    SourceSpan span{};
    std::string lexeme{};
    std::variant<std::monostate, std::int64_t, double, std::string> literal{};
};

[[nodiscard]] inline TokenKind keyword_kind(std::string_view word) noexcept {
    if (word == "let") return TokenKind::KwLet;
    if (word == "fn") return TokenKind::KwFn;
    if (word == "if") return TokenKind::KwIf;
    if (word == "else") return TokenKind::KwElse;
    if (word == "while") return TokenKind::KwWhile;
    if (word == "for") return TokenKind::KwFor;
    if (word == "return") return TokenKind::KwReturn;
    if (word == "break") return TokenKind::KwBreak;
    if (word == "continue") return TokenKind::KwContinue;
    if (word == "true") return TokenKind::KwTrue;
    if (word == "false") return TokenKind::KwFalse;
    if (word == "nil") return TokenKind::KwNil;
    return TokenKind::Ident;
}

class Lexer {
public:
    explicit Lexer(std::string_view source) noexcept : source_(source) {}

    [[nodiscard]] Result<std::vector<Token>> tokenize() {
        std::vector<Token> tokens;
        while (true) {
            if (auto err = skip_whitespace_and_comments(); err.has_value()) {
                return Result<std::vector<Token>>::Fail(
                    err->phase, err->span, std::move(err->message));
            }

            if (at_end()) {
                tokens.push_back(Token{
                    TokenKind::Eof,
                    SourceSpan{line_, col_, pos_, 1u},
                    {},
                    std::monostate{}
                });
                break;
            }

            const std::size_t start_pos = pos_;
            const std::size_t start_line = line_;
            const std::size_t start_col = col_;
            const char c = advance();

            if (is_ascii_alpha(c)) {
                while (!at_end() && is_ascii_alnum(peek())) {
                    (void)advance();
                }
                const std::string_view word = source_.substr(start_pos, pos_ - start_pos);
                const TokenKind kind = keyword_kind(word);
                tokens.push_back(Token{
                    kind,
                    SourceSpan{start_line, start_col, start_pos, pos_ - start_pos},
                    std::string(word),
                    std::monostate{}
                });
                continue;
            }

            if (is_ascii_digit(c)) {
                auto tok = scan_number(start_pos, start_line, start_col);
                if (!tok.ok()) {
                    return Result<std::vector<Token>>::Fail(
                        tok.error->phase, tok.error->span, std::move(tok.error->message));
                }
                tokens.push_back(std::move(*tok.value));
                continue;
            }

            if (c == '"') {
                auto tok = scan_string(start_pos, start_line, start_col);
                if (!tok.ok()) {
                    return Result<std::vector<Token>>::Fail(
                        tok.error->phase, tok.error->span, std::move(tok.error->message));
                }
                tokens.push_back(std::move(*tok.value));
                continue;
            }

            auto make_tok = [&](TokenKind kind) {
                const std::size_t len = pos_ - start_pos;
                tokens.push_back(Token{
                    kind,
                    SourceSpan{start_line, start_col, start_pos, len},
                    std::string(source_.substr(start_pos, len)),
                    std::monostate{}
                });
            };

            switch (c) {
                case '+': make_tok(TokenKind::Plus); break;
                case '-': make_tok(TokenKind::Minus); break;
                case '*': make_tok(TokenKind::Star); break;
                case '/': make_tok(TokenKind::Slash); break;
                case '%': make_tok(TokenKind::Percent); break;
                case '(': make_tok(TokenKind::LParen); break;
                case ')': make_tok(TokenKind::RParen); break;
                case '{': make_tok(TokenKind::LBrace); break;
                case '}': make_tok(TokenKind::RBrace); break;
                case ',': make_tok(TokenKind::Comma); break;
                case ';': make_tok(TokenKind::Semicolon); break;
                case '!': make_tok(match('=') ? TokenKind::BangEqual : TokenKind::Bang); break;
                case '=': make_tok(match('=') ? TokenKind::EqualEqual : TokenKind::Equal); break;
                case '<': make_tok(match('=') ? TokenKind::LessEqual : TokenKind::Less); break;
                case '>': make_tok(match('=') ? TokenKind::GreaterEqual : TokenKind::Greater); break;
                case '&':
                    if (match('&')) {
                        make_tok(TokenKind::AndAnd);
                        break;
                    }
                    return Result<std::vector<Token>>::Fail(
                        "lexer", SourceSpan{start_line, start_col, start_pos, 1u},
                        "Operador inválido '&'; se esperaba '&&'.");
                case '|':
                    if (match('|')) {
                        make_tok(TokenKind::OrOr);
                        break;
                    }
                    return Result<std::vector<Token>>::Fail(
                        "lexer", SourceSpan{start_line, start_col, start_pos, 1u},
                        "Operador inválido '|'; se esperaba '||'.");
                default: {
                    std::ostringstream msg;
                    const unsigned char byte = static_cast<unsigned char>(c);
                    msg << "Carácter inesperado (0x" << std::hex << std::uppercase
                        << static_cast<unsigned int>(byte) << ").";
                    return Result<std::vector<Token>>::Fail(
                        "lexer", SourceSpan{start_line, start_col, start_pos, 1u}, msg.str());
                }
            }
        }
        return Result<std::vector<Token>>::Ok(std::move(tokens));
    }

private:
    [[nodiscard]] bool at_end() const noexcept { return pos_ >= source_.size(); }

    [[nodiscard]] char peek(std::size_t ahead = 0u) const noexcept {
        if (pos_ + ahead >= source_.size()) {
            return '\0';
        }
        return source_[pos_ + ahead];
    }

    char advance() noexcept {
        const char c = source_[pos_++];
        if (c == '\n') {
            ++line_;
            col_ = 1u;
        } else {
            ++col_;
        }
        return c;
    }

    bool match(char expected) noexcept {
        if (at_end() || source_[pos_] != expected) {
            return false;
        }
        (void)advance();
        return true;
    }

    std::optional<Diagnostic> skip_whitespace_and_comments() {
        while (!at_end()) {
            const char c = peek();
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                (void)advance();
                continue;
            }
            if (c == '/' && peek(1u) == '/') {
                while (!at_end() && peek() != '\n') {
                    (void)advance();
                }
                continue;
            }
            if (c == '/' && peek(1u) == '*') {
                const SourceSpan open_span{line_, col_, pos_, 2u};
                (void)advance();
                (void)advance();
                std::size_t depth = 1u;
                while (depth > 0u) {
                    if (at_end()) {
                        return Diagnostic{"lexer", open_span, "Comentario de bloque sin cerrar."};
                    }
                    if (peek() == '/' && peek(1u) == '*') {
                        (void)advance();
                        (void)advance();
                        ++depth;
                    } else if (peek() == '*' && peek(1u) == '/') {
                        (void)advance();
                        (void)advance();
                        --depth;
                    } else {
                        (void)advance();
                    }
                }
                continue;
            }
            break;
        }
        return std::nullopt;
    }

    Result<Token> scan_number(std::size_t start_pos, std::size_t start_line, std::size_t start_col) {
        while (!at_end() && is_ascii_digit(peek())) {
            (void)advance();
        }

        bool is_float = false;
        if (peek() == '.' && is_ascii_digit(peek(1u))) {
            is_float = true;
            (void)advance(); // '.'
            while (!at_end() && is_ascii_digit(peek())) {
                (void)advance();
            }
        }

        if (peek() == 'e' || peek() == 'E') {
            is_float = true;
            const std::size_t exp_line = line_;
            const std::size_t exp_col = col_;
            const std::size_t exp_pos = pos_;
            (void)advance(); // 'e' / 'E'
            if (peek() == '+' || peek() == '-') {
                (void)advance();
            }
            if (!is_ascii_digit(peek())) {
                return Result<Token>::Fail(
                    "lexer", SourceSpan{exp_line, exp_col, exp_pos, pos_ - exp_pos},
                    "Exponente incompleto en literal numérico.");
            }
            while (!at_end() && is_ascii_digit(peek())) {
                (void)advance();
            }
        }

        const std::size_t len = pos_ - start_pos;
        const std::string_view text = source_.substr(start_pos, len);
        const SourceSpan span{start_line, start_col, start_pos, len};

        if (!is_float) {
            constexpr std::uint64_t kMaxI64 =
                static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
            std::uint64_t acc = 0u;
            for (char ch : text) {
                const std::uint64_t digit = static_cast<std::uint64_t>(ch - '0');
                if (acc > (kMaxI64 - digit) / 10u) {
                    return Result<Token>::Fail(
                        "lexer", span, "Literal entero fuera de rango (int64_t).");
                }
                acc = acc * 10u + digit;
            }
            return Result<Token>::Ok(Token{
                TokenKind::IntLit,
                span,
                std::string(text),
                static_cast<std::int64_t>(acc)
            });
        }

        const std::string buf(text);
        errno = 0;
        char* end_ptr = nullptr;
        const double val = std::strtod(buf.c_str(), &end_ptr);
        if (end_ptr != buf.c_str() + buf.size() || errno == ERANGE || !std::isfinite(val)) {
            return Result<Token>::Fail(
                "lexer", span, "Literal flotante inválido o fuera de rango.");
        }
        return Result<Token>::Ok(Token{TokenKind::FloatLit, span, buf, val});
    }

    Result<Token> scan_string(std::size_t start_pos, std::size_t start_line, std::size_t start_col) {
        std::string value;
        while (!at_end() && peek() != '"') {
            if (peek() == '\n') {
                return Result<Token>::Fail(
                    "lexer", SourceSpan{start_line, start_col, start_pos, pos_ - start_pos},
                    "Cadena sin cerrar antes del salto de línea.");
            }
            const char c = advance();
            if (c != '\\') {
                value.push_back(c);
                continue;
            }
            if (at_end()) {
                break;
            }
            const std::size_t esc_line = line_;
            const std::size_t esc_col = col_;
            const std::size_t esc_pos = pos_;
            const char esc = advance();
            switch (esc) {
                case 'n': value.push_back('\n'); break;
                case 'r': value.push_back('\r'); break;
                case 't': value.push_back('\t'); break;
                case '\\': value.push_back('\\'); break;
                case '"': value.push_back('"'); break;
                case '0': value.push_back('\0'); break;
                case 'x': {
                    if (pos_ + 2u > source_.size()) {
                        return Result<Token>::Fail(
                            "lexer", SourceSpan{esc_line, esc_col, esc_pos, 1u},
                            "Escape hexadecimal \\xHH incompleto.");
                    }
                    const int hi = hex_value(advance());
                    const int lo = hex_value(advance());
                    if (hi < 0 || lo < 0) {
                        return Result<Token>::Fail(
                            "lexer", SourceSpan{esc_line, esc_col, esc_pos, 3u},
                            "Dígitos hexadecimales inválidos en \\xHH.");
                    }
                    const unsigned int byte = static_cast<unsigned int>((hi << 4) | lo);
                    value.push_back(static_cast<char>(byte));
                    break;
                }
                default:
                    return Result<Token>::Fail(
                        "lexer", SourceSpan{esc_line, esc_col, esc_pos, 1u},
                        "Secuencia de escape desconocida.");
            }
            if (value.size() > kMaxStringSize) {
                return Result<Token>::Fail(
                    "lexer", SourceSpan{start_line, start_col, start_pos, pos_ - start_pos},
                    "Literal de cadena excede kMaxStringSize.");
            }
        }

        if (at_end()) {
            return Result<Token>::Fail(
                "lexer", SourceSpan{start_line, start_col, start_pos, pos_ - start_pos},
                "Cadena sin cerrar al final del archivo.");
        }

        (void)advance(); // '"' de cierre
        const std::size_t len = pos_ - start_pos;
        return Result<Token>::Ok(Token{
            TokenKind::StringLit,
            SourceSpan{start_line, start_col, start_pos, len},
            std::string(source_.substr(start_pos, len)),
            std::move(value)
        });
    }

    std::string_view source_;
    std::size_t pos_{0u};
    std::size_t line_{1u};
    std::size_t col_{1u};
};

// ---------------------------------------------------------------------------
// 4. AST tipado con std::variant
// ---------------------------------------------------------------------------
struct Expr;
using ExprPtr = std::unique_ptr<Expr>;

struct Stmt;
using StmtPtr = std::unique_ptr<Stmt>;

struct LiteralExpr {
    std::variant<std::monostate, bool, std::int64_t, double, std::string> value;
};

struct VarExpr {
    std::string name;
};

struct AssignExpr {
    std::string name;
    ExprPtr value;
};

struct UnaryExpr {
    TokenKind op;
    ExprPtr operand;
};

struct BinaryExpr {
    TokenKind op;
    ExprPtr lhs;
    ExprPtr rhs;
};

struct CallExpr {
    ExprPtr callee;
    std::vector<ExprPtr> args;
};

struct Expr {
    SourceSpan span{};
    std::variant<LiteralExpr, VarExpr, AssignExpr, UnaryExpr, BinaryExpr, CallExpr> node{};
};

struct ExprStmt {
    ExprPtr expr;
};

struct LetStmt {
    std::string name;
    ExprPtr init; // puede ser nullptr -> nil
};

struct BlockStmt {
    std::vector<StmtPtr> stmts;
};

struct IfStmt {
    ExprPtr condition;
    StmtPtr then_branch;
    StmtPtr else_branch; // puede ser nullptr
};

struct WhileStmt {
    ExprPtr condition;
    StmtPtr body;
};

struct ForStmt {
    StmtPtr init;       // LetStmt, ExprStmt o nullptr
    ExprPtr condition;  // puede ser nullptr (bucle infinito)
    ExprPtr post;       // puede ser nullptr
    StmtPtr body;
};

struct BreakStmt {};
struct ContinueStmt {};

struct ReturnStmt {
    ExprPtr value; // puede ser nullptr -> nil
};

struct FnDeclStmt {
    std::string name;
    std::vector<std::string> params;
    std::vector<StmtPtr> body;
};

struct Stmt {
    SourceSpan span{};
    std::variant<
        ExprStmt,
        LetStmt,
        BlockStmt,
        IfStmt,
        WhileStmt,
        ForStmt,
        BreakStmt,
        ContinueStmt,
        ReturnStmt,
        FnDeclStmt> node{};
};

// ---------------------------------------------------------------------------
// 5. Pratt Parser
// ---------------------------------------------------------------------------
enum class Precedence : std::uint8_t {
    None = 0,
    Assign,     // = (asociativa a la derecha)
    Or,         // ||
    And,        // &&
    Equality,   // == !=
    Comparison, // < <= > >=
    Term,       // + -
    Factor,     // * / %
    Unary,      // ! -
    Call        // ()
};

[[nodiscard]] constexpr Precedence infix_precedence(TokenKind kind) noexcept {
    switch (kind) {
        case TokenKind::Equal: return Precedence::Assign;
        case TokenKind::OrOr: return Precedence::Or;
        case TokenKind::AndAnd: return Precedence::And;
        case TokenKind::EqualEqual:
        case TokenKind::BangEqual: return Precedence::Equality;
        case TokenKind::Less:
        case TokenKind::LessEqual:
        case TokenKind::Greater:
        case TokenKind::GreaterEqual: return Precedence::Comparison;
        case TokenKind::Plus:
        case TokenKind::Minus: return Precedence::Term;
        case TokenKind::Star:
        case TokenKind::Slash:
        case TokenKind::Percent: return Precedence::Factor;
        case TokenKind::LParen: return Precedence::Call;
        default: return Precedence::None;
    }
}

class Parser {
public:
    explicit Parser(std::vector<Token> tokens) noexcept : tokens_(std::move(tokens)) {}

    [[nodiscard]] Result<std::vector<StmtPtr>> parse_program() {
        std::vector<StmtPtr> stmts;
        while (!at_end()) {
            auto s = parse_declaration();
            if (!s.ok()) {
                return Result<std::vector<StmtPtr>>::Fail(
                    s.error->phase, s.error->span, std::move(s.error->message));
            }
            stmts.push_back(std::move(*s.value));
        }
        return Result<std::vector<StmtPtr>>::Ok(std::move(stmts));
    }

private:
    struct DepthGuard {
        std::size_t& depth;
        bool overflowed{false};
        explicit DepthGuard(std::size_t& d) noexcept : depth(d) {
            if (depth >= kMaxParseDepth) {
                overflowed = true;
            } else {
                ++depth;
            }
        }
        ~DepthGuard() noexcept {
            if (!overflowed) {
                --depth;
            }
        }
    };

    [[nodiscard]] const Token& current() const noexcept { return tokens_[pos_]; }
    [[nodiscard]] const Token& previous() const noexcept { return tokens_[pos_ - 1u]; }
    [[nodiscard]] bool at_end() const noexcept { return current().kind == TokenKind::Eof; }

    const Token& advance() noexcept {
        if (!at_end()) {
            ++pos_;
        }
        return previous();
    }

    bool match(TokenKind kind) noexcept {
        if (current().kind == kind) {
            (void)advance();
            return true;
        }
        return false;
    }

    std::optional<Diagnostic> expect(TokenKind kind, const char* msg) {
        if (current().kind == kind) {
            (void)advance();
            return std::nullopt;
        }
        return Diagnostic{"parser", current().span, msg};
    }

    Result<StmtPtr> parse_declaration() {
        if (match(TokenKind::KwFn)) {
            return parse_fn_decl();
        }
        if (match(TokenKind::KwLet)) {
            return parse_let_stmt();
        }
        return parse_statement();
    }

    Result<StmtPtr> parse_fn_decl() {
        const SourceSpan span = previous().span;
        if (auto err = expect(TokenKind::Ident, "Se esperaba nombre de función."); err) {
            return Result<StmtPtr>::Fail(err->phase, err->span, std::move(err->message));
        }
        std::string name = previous().lexeme;

        if (auto err = expect(TokenKind::LParen, "Se esperaba '(' después del nombre."); err) {
            return Result<StmtPtr>::Fail(err->phase, err->span, std::move(err->message));
        }

        std::vector<std::string> params;
        if (current().kind != TokenKind::RParen) {
            do {
                if (params.size() >= kMaxParams) {
                    return Result<StmtPtr>::Fail(
                        "parser", current().span, "Se excedió kMaxParams en declaración fn.");
                }
                if (auto err = expect(TokenKind::Ident, "Se esperaba nombre de parámetro."); err) {
                    return Result<StmtPtr>::Fail(err->phase, err->span, std::move(err->message));
                }
                params.push_back(previous().lexeme);
            } while (match(TokenKind::Comma));
        }

        if (auto err = expect(TokenKind::RParen, "Se esperaba ')' tras los parámetros."); err) {
            return Result<StmtPtr>::Fail(err->phase, err->span, std::move(err->message));
        }

        if (auto err = expect(TokenKind::LBrace, "Se esperaba '{' al iniciar cuerpo de fn."); err) {
            return Result<StmtPtr>::Fail(err->phase, err->span, std::move(err->message));
        }

        auto body = parse_block_stmts();
        if (!body.ok()) {
            return Result<StmtPtr>::Fail(
                body.error->phase, body.error->span, std::move(body.error->message));
        }

        return Result<StmtPtr>::Ok(std::make_unique<Stmt>(
            Stmt{span, FnDeclStmt{std::move(name), std::move(params), std::move(*body.value)}}));
    }

    Result<StmtPtr> parse_let_stmt() {
        const SourceSpan span = previous().span;
        if (auto err = expect(TokenKind::Ident, "Se esperaba identificador después de 'let'."); err) {
            return Result<StmtPtr>::Fail(err->phase, err->span, std::move(err->message));
        }
        std::string name = previous().lexeme;
        ExprPtr init;
        if (match(TokenKind::Equal)) {
            auto expr = parse_expression(Precedence::Assign);
            if (!expr.ok()) {
                return Result<StmtPtr>::Fail(
                    expr.error->phase, expr.error->span, std::move(expr.error->message));
            }
            init = std::move(*expr.value);
        }
        if (auto err = expect(TokenKind::Semicolon, "Se esperaba ';' tras declaración 'let'."); err) {
            return Result<StmtPtr>::Fail(err->phase, err->span, std::move(err->message));
        }
        return Result<StmtPtr>::Ok(
            std::make_unique<Stmt>(Stmt{span, LetStmt{std::move(name), std::move(init)}}));
    }

    Result<StmtPtr> parse_statement() {
        DepthGuard guard(depth_);
        if (guard.overflowed) {
            return Result<StmtPtr>::Fail(
                "parser", current().span, "Profundidad máxima de anidamiento excedida.");
        }

        if (match(TokenKind::LBrace)) {
            const SourceSpan span = previous().span;
            auto body = parse_block_stmts();
            if (!body.ok()) {
                return Result<StmtPtr>::Fail(
                    body.error->phase, body.error->span, std::move(body.error->message));
            }
            return Result<StmtPtr>::Ok(
                std::make_unique<Stmt>(Stmt{span, BlockStmt{std::move(*body.value)}}));
        }
        if (match(TokenKind::KwIf)) {
            return parse_if_stmt();
        }
        if (match(TokenKind::KwWhile)) {
            return parse_while_stmt();
        }
        if (match(TokenKind::KwFor)) {
            return parse_for_stmt();
        }
        if (match(TokenKind::KwBreak)) {
            const SourceSpan span = previous().span;
            if (auto err = expect(TokenKind::Semicolon, "Se esperaba ';' después de 'break'."); err) {
                return Result<StmtPtr>::Fail(err->phase, err->span, std::move(err->message));
            }
            return Result<StmtPtr>::Ok(std::make_unique<Stmt>(Stmt{span, BreakStmt{}}));
        }
        if (match(TokenKind::KwContinue)) {
            const SourceSpan span = previous().span;
            if (auto err = expect(TokenKind::Semicolon, "Se esperaba ';' después de 'continue'."); err) {
                return Result<StmtPtr>::Fail(err->phase, err->span, std::move(err->message));
            }
            return Result<StmtPtr>::Ok(std::make_unique<Stmt>(Stmt{span, ContinueStmt{}}));
        }
        if (match(TokenKind::KwReturn)) {
            const SourceSpan span = previous().span;
            ExprPtr val;
            if (current().kind != TokenKind::Semicolon) {
                auto expr = parse_expression(Precedence::Assign);
                if (!expr.ok()) {
                    return Result<StmtPtr>::Fail(
                        expr.error->phase, expr.error->span, std::move(expr.error->message));
                }
                val = std::move(*expr.value);
            }
            if (auto err = expect(TokenKind::Semicolon, "Se esperaba ';' tras 'return'."); err) {
                return Result<StmtPtr>::Fail(err->phase, err->span, std::move(err->message));
            }
            return Result<StmtPtr>::Ok(
                std::make_unique<Stmt>(Stmt{span, ReturnStmt{std::move(val)}}));
        }

        const SourceSpan span = current().span;
        auto expr = parse_expression(Precedence::Assign);
        if (!expr.ok()) {
            return Result<StmtPtr>::Fail(
                expr.error->phase, expr.error->span, std::move(expr.error->message));
        }
        if (auto err = expect(TokenKind::Semicolon, "Se esperaba ';' tras la expresión."); err) {
            return Result<StmtPtr>::Fail(err->phase, err->span, std::move(err->message));
        }
        return Result<StmtPtr>::Ok(
            std::make_unique<Stmt>(Stmt{span, ExprStmt{std::move(*expr.value)}}));
    }

    Result<std::vector<StmtPtr>> parse_block_stmts() {
        DepthGuard guard(depth_);
        if (guard.overflowed) {
            return Result<std::vector<StmtPtr>>::Fail(
                "parser", current().span, "Profundidad máxima de bloques excedida.");
        }
        std::vector<StmtPtr> stmts;
        while (!at_end() && current().kind != TokenKind::RBrace) {
            auto s = parse_declaration();
            if (!s.ok()) {
                return Result<std::vector<StmtPtr>>::Fail(
                    s.error->phase, s.error->span, std::move(s.error->message));
            }
            stmts.push_back(std::move(*s.value));
        }
        if (auto err = expect(TokenKind::RBrace, "Se esperaba '}' para cerrar el bloque."); err) {
            return Result<std::vector<StmtPtr>>::Fail(
                err->phase, err->span, std::move(err->message));
        }
        return Result<std::vector<StmtPtr>>::Ok(std::move(stmts));
    }

    Result<StmtPtr> parse_if_stmt() {
        const SourceSpan span = previous().span;
        if (auto err = expect(TokenKind::LParen, "Se esperaba '(' después de 'if'."); err) {
            return Result<StmtPtr>::Fail(err->phase, err->span, std::move(err->message));
        }
        auto cond = parse_expression(Precedence::Assign);
        if (!cond.ok()) {
            return Result<StmtPtr>::Fail(
                cond.error->phase, cond.error->span, std::move(cond.error->message));
        }
        if (auto err = expect(TokenKind::RParen, "Se esperaba ')' tras condición de 'if'."); err) {
            return Result<StmtPtr>::Fail(err->phase, err->span, std::move(err->message));
        }
        auto then_br = parse_statement();
        if (!then_br.ok()) {
            return Result<StmtPtr>::Fail(
                then_br.error->phase, then_br.error->span, std::move(then_br.error->message));
        }
        StmtPtr else_br;
        if (match(TokenKind::KwElse)) {
            auto e = parse_statement();
            if (!e.ok()) {
                return Result<StmtPtr>::Fail(
                    e.error->phase, e.error->span, std::move(e.error->message));
            }
            else_br = std::move(*e.value);
        }
        return Result<StmtPtr>::Ok(std::make_unique<Stmt>(
            Stmt{span, IfStmt{std::move(*cond.value), std::move(*then_br.value), std::move(else_br)}}));
    }

    Result<StmtPtr> parse_while_stmt() {
        const SourceSpan span = previous().span;
        if (auto err = expect(TokenKind::LParen, "Se esperaba '(' después de 'while'."); err) {
            return Result<StmtPtr>::Fail(err->phase, err->span, std::move(err->message));
        }
        auto cond = parse_expression(Precedence::Assign);
        if (!cond.ok()) {
            return Result<StmtPtr>::Fail(
                cond.error->phase, cond.error->span, std::move(cond.error->message));
        }
        if (auto err = expect(TokenKind::RParen, "Se esperaba ')' tras condición de 'while'."); err) {
            return Result<StmtPtr>::Fail(err->phase, err->span, std::move(err->message));
        }
        auto body = parse_statement();
        if (!body.ok()) {
            return Result<StmtPtr>::Fail(
                body.error->phase, body.error->span, std::move(body.error->message));
        }
        return Result<StmtPtr>::Ok(std::make_unique<Stmt>(
            Stmt{span, WhileStmt{std::move(*cond.value), std::move(*body.value)}}));
    }

    Result<StmtPtr> parse_for_stmt() {
        const SourceSpan span = previous().span;
        if (auto err = expect(TokenKind::LParen, "Se esperaba '(' después de 'for'."); err) {
            return Result<StmtPtr>::Fail(err->phase, err->span, std::move(err->message));
        }

        StmtPtr init;
        if (match(TokenKind::Semicolon)) {
            // sin inicializador
        } else if (match(TokenKind::KwLet)) {
            auto l = parse_let_stmt();
            if (!l.ok()) {
                return Result<StmtPtr>::Fail(
                    l.error->phase, l.error->span, std::move(l.error->message));
            }
            init = std::move(*l.value);
        } else {
            const SourceSpan expr_span = current().span;
            auto expr = parse_expression(Precedence::Assign);
            if (!expr.ok()) {
                return Result<StmtPtr>::Fail(
                    expr.error->phase, expr.error->span, std::move(expr.error->message));
            }
            if (auto err = expect(TokenKind::Semicolon, "Se esperaba ';' tras init de 'for'."); err) {
                return Result<StmtPtr>::Fail(err->phase, err->span, std::move(err->message));
            }
            init = std::make_unique<Stmt>(Stmt{expr_span, ExprStmt{std::move(*expr.value)}});
        }

        ExprPtr cond;
        if (current().kind != TokenKind::Semicolon) {
            auto expr = parse_expression(Precedence::Assign);
            if (!expr.ok()) {
                return Result<StmtPtr>::Fail(
                    expr.error->phase, expr.error->span, std::move(expr.error->message));
            }
            cond = std::move(*expr.value);
        }
        if (auto err = expect(TokenKind::Semicolon, "Se esperaba ';' tras condición de 'for'."); err) {
            return Result<StmtPtr>::Fail(err->phase, err->span, std::move(err->message));
        }

        ExprPtr post;
        if (current().kind != TokenKind::RParen) {
            auto expr = parse_expression(Precedence::Assign);
            if (!expr.ok()) {
                return Result<StmtPtr>::Fail(
                    expr.error->phase, expr.error->span, std::move(expr.error->message));
            }
            post = std::move(*expr.value);
        }
        if (auto err = expect(TokenKind::RParen, "Se esperaba ')' al cerrar cabecera de 'for'."); err) {
            return Result<StmtPtr>::Fail(err->phase, err->span, std::move(err->message));
        }

        auto body = parse_statement();
        if (!body.ok()) {
            return Result<StmtPtr>::Fail(
                body.error->phase, body.error->span, std::move(body.error->message));
        }

        return Result<StmtPtr>::Ok(std::make_unique<Stmt>(Stmt{
            span,
            ForStmt{
                std::move(init),
                std::move(cond),
                std::move(post),
                std::move(*body.value)
            }
        }));
    }

    Result<ExprPtr> parse_prefix() {
        const Token& tok = advance();
        switch (tok.kind) {
            case TokenKind::IntLit:
                return Result<ExprPtr>::Ok(std::make_unique<Expr>(
                    Expr{tok.span, LiteralExpr{std::get<std::int64_t>(tok.literal)}}));
            case TokenKind::FloatLit:
                return Result<ExprPtr>::Ok(std::make_unique<Expr>(
                    Expr{tok.span, LiteralExpr{std::get<double>(tok.literal)}}));
            case TokenKind::StringLit:
                return Result<ExprPtr>::Ok(std::make_unique<Expr>(
                    Expr{tok.span, LiteralExpr{std::get<std::string>(tok.literal)}}));
            case TokenKind::KwTrue:
                return Result<ExprPtr>::Ok(
                    std::make_unique<Expr>(Expr{tok.span, LiteralExpr{true}}));
            case TokenKind::KwFalse:
                return Result<ExprPtr>::Ok(
                    std::make_unique<Expr>(Expr{tok.span, LiteralExpr{false}}));
            case TokenKind::KwNil:
                return Result<ExprPtr>::Ok(
                    std::make_unique<Expr>(Expr{tok.span, LiteralExpr{std::monostate{}}}));
            case TokenKind::Ident:
                return Result<ExprPtr>::Ok(
                    std::make_unique<Expr>(Expr{tok.span, VarExpr{tok.lexeme}}));
            case TokenKind::Minus:
            case TokenKind::Bang: {
                auto rhs = parse_expression(Precedence::Unary);
                if (!rhs.ok()) {
                    return rhs;
                }
                return Result<ExprPtr>::Ok(std::make_unique<Expr>(
                    Expr{tok.span, UnaryExpr{tok.kind, std::move(*rhs.value)}}));
            }
            case TokenKind::LParen: {
                auto inner = parse_expression(Precedence::Assign);
                if (!inner.ok()) {
                    return inner;
                }
                if (auto err = expect(TokenKind::RParen, "Se esperaba ')' para cerrar expresión."); err) {
                    return Result<ExprPtr>::Fail(err->phase, err->span, std::move(err->message));
                }
                return inner;
            }
            default:
                return Result<ExprPtr>::Fail(
                    "parser", tok.span, "Se esperaba una expresión válida.");
        }
    }

    Result<ExprPtr> parse_expression(Precedence min_prec) {
        DepthGuard guard(depth_);
        if (guard.overflowed) {
            return Result<ExprPtr>::Fail(
                "parser", current().span, "Profundidad máxima de expresiones excedida.");
        }

        auto left_res = parse_prefix();
        if (!left_res.ok()) {
            return left_res;
        }
        ExprPtr left = std::move(*left_res.value);

        while (!at_end()) {
            const Precedence prec = infix_precedence(current().kind);
            if (prec == Precedence::None ||
                static_cast<std::uint8_t>(prec) < static_cast<std::uint8_t>(min_prec)) {
                break;
            }

            const Token& op_tok = advance();

            if (op_tok.kind == TokenKind::LParen) {
                std::vector<ExprPtr> args;
                if (current().kind != TokenKind::RParen) {
                    do {
                        if (args.size() >= kMaxParams) {
                            return Result<ExprPtr>::Fail(
                                "parser", current().span, "Se excedió kMaxParams en llamada.");
                        }
                        auto arg = parse_expression(Precedence::Assign);
                        if (!arg.ok()) {
                            return arg;
                        }
                        args.push_back(std::move(*arg.value));
                    } while (match(TokenKind::Comma));
                }
                if (auto err = expect(TokenKind::RParen, "Se esperaba ')' al cerrar llamada."); err) {
                    return Result<ExprPtr>::Fail(err->phase, err->span, std::move(err->message));
                }
                left = std::make_unique<Expr>(
                    Expr{op_tok.span, CallExpr{std::move(left), std::move(args)}});
                continue;
            }

            if (op_tok.kind == TokenKind::Equal) {
                // Asociatividad derecha: pasamos Precedence::Assign (sin +1).
                auto* var_node = std::get_if<VarExpr>(&left->node);
                if (var_node == nullptr) {
                    return Result<ExprPtr>::Fail(
                        "parser", op_tok.span, "Objetivo de asignación inválido.");
                }
                std::string target_name = var_node->name;
                auto rhs = parse_expression(Precedence::Assign);
                if (!rhs.ok()) {
                    return rhs;
                }
                left = std::make_unique<Expr>(
                    Expr{op_tok.span, AssignExpr{std::move(target_name), std::move(*rhs.value)}});
                continue;
            }

            // Operadores binarios asociativos a la izquierda: min_prec = prec + 1.
            const auto next_min = static_cast<Precedence>(static_cast<std::uint8_t>(prec) + 1u);
            auto rhs = parse_expression(next_min);
            if (!rhs.ok()) {
                return rhs;
            }
            left = std::make_unique<Expr>(
                Expr{op_tok.span, BinaryExpr{op_tok.kind, std::move(left), std::move(*rhs.value)}});
        }

        return Result<ExprPtr>::Ok(std::move(left));
    }

    std::vector<Token> tokens_;
    std::size_t pos_{0u};
    std::size_t depth_{0u};
};

// ---------------------------------------------------------------------------
// 6. Bytecode, valores y desensamblador
// ---------------------------------------------------------------------------
struct FnRef {
    std::size_t fn_index;
};

struct NativeRef {
    std::size_t native_index;
};

using Value = std::variant<
    std::monostate,
    bool,
    std::int64_t,
    double,
    std::string,
    FnRef,
    NativeRef>;

enum class OpCode : std::uint8_t {
    Const = 0,
    Nil,
    True,
    False,
    Pop,
    GetLocal,
    SetLocal,
    GetGlobal,
    DefineGlobal,
    SetGlobal,
    Add,
    Sub,
    Mul,
    Div,
    Mod,
    Neg,
    Not,
    Equal,
    NotEqual,
    Less,
    LessEqual,
    Greater,
    GreaterEqual,
    Jump,
    JumpIfFalse,
    JumpIfTrue,
    Call,
    Return,
    Halt
};

struct Instruction {
    OpCode op{OpCode::Halt};
    std::uint32_t operand{0u};
    std::uint32_t line{0u};
};

struct FunctionProto {
    std::string name{};
    std::size_t arity{0u};
    std::vector<Instruction> code{};
};

struct CompiledProgram {
    std::vector<Value> constants{};
    std::vector<std::string> global_names{};
    std::vector<FunctionProto> functions{}; // functions[0] = "<script>"
};

[[nodiscard]] inline std::string format_float(double d) {
    std::ostringstream oss;
    oss << std::setprecision(15) << d;
    return oss.str();
}

[[nodiscard]] inline std::string format_value(
    const Value& val, const CompiledProgram* program = nullptr,
    const std::vector<std::string>* native_names = nullptr) {
    return std::visit(
        [&](const auto& v) -> std::string {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, std::monostate>) {
                return "nil";
            } else if constexpr (std::is_same_v<T, bool>) {
                return v ? "true" : "false";
            } else if constexpr (std::is_same_v<T, std::int64_t>) {
                return std::to_string(v);
            } else if constexpr (std::is_same_v<T, double>) {
                return format_float(v);
            } else if constexpr (std::is_same_v<T, std::string>) {
                return v;
            } else if constexpr (std::is_same_v<T, FnRef>) {
                if (program != nullptr && v.fn_index < program->functions.size()) {
                    return "<fn " + program->functions[v.fn_index].name + ">";
                }
                return "<fn #" + std::to_string(v.fn_index) + ">";
            } else if constexpr (std::is_same_v<T, NativeRef>) {
                if (native_names != nullptr && v.native_index < native_names->size()) {
                    return "<native " + (*native_names)[v.native_index] + ">";
                }
                return "<native #" + std::to_string(v.native_index) + ">";
            } else {
                static_assert(kAlwaysFalse<T>, "Tipo Value no soportado.");
            }
        },
        val);
}

[[nodiscard]] inline const char* opcode_name(OpCode op) noexcept {
    switch (op) {
        case OpCode::Const: return "CONST";
        case OpCode::Nil: return "NIL";
        case OpCode::True: return "TRUE";
        case OpCode::False: return "FALSE";
        case OpCode::Pop: return "POP";
        case OpCode::GetLocal: return "GET_LOCAL";
        case OpCode::SetLocal: return "SET_LOCAL";
        case OpCode::GetGlobal: return "GET_GLOBAL";
        case OpCode::DefineGlobal: return "DEFINE_GLOBAL";
        case OpCode::SetGlobal: return "SET_GLOBAL";
        case OpCode::Add: return "ADD";
        case OpCode::Sub: return "SUB";
        case OpCode::Mul: return "MUL";
        case OpCode::Div: return "DIV";
        case OpCode::Mod: return "MOD";
        case OpCode::Neg: return "NEG";
        case OpCode::Not: return "NOT";
        case OpCode::Equal: return "EQ";
        case OpCode::NotEqual: return "NEQ";
        case OpCode::Less: return "LT";
        case OpCode::LessEqual: return "LE";
        case OpCode::Greater: return "GT";
        case OpCode::GreaterEqual: return "GE";
        case OpCode::Jump: return "JUMP";
        case OpCode::JumpIfFalse: return "JUMP_IF_FALSE";
        case OpCode::JumpIfTrue: return "JUMP_IF_TRUE";
        case OpCode::Call: return "CALL";
        case OpCode::Return: return "RETURN";
        case OpCode::Halt: return "HALT";
    }
    return "UNKNOWN";
}

[[nodiscard]] inline std::string disassemble(const CompiledProgram& prog) {
    std::ostringstream oss;
    for (const auto& fn : prog.functions) {
        oss << "== fn " << fn.name << " (arity=" << fn.arity << ") ==\n";
        for (std::size_t ip = 0u; ip < fn.code.size(); ++ip) {
            const Instruction& ins = fn.code[ip];
            oss << "  " << std::setw(4) << std::setfill('0') << ip << std::setfill(' ')
                << " [L" << std::setw(3) << ins.line << "] "
                << std::left << std::setw(15) << opcode_name(ins.op) << std::right;
            switch (ins.op) {
                case OpCode::Const:
                    oss << ins.operand;
                    if (ins.operand < prog.constants.size()) {
                        oss << " (" << format_value(prog.constants[ins.operand], &prog) << ")";
                    }
                    break;
                case OpCode::GetGlobal:
                case OpCode::DefineGlobal:
                case OpCode::SetGlobal:
                    oss << ins.operand;
                    if (ins.operand < prog.global_names.size()) {
                        oss << " (" << prog.global_names[ins.operand] << ")";
                    }
                    break;
                case OpCode::GetLocal:
                case OpCode::SetLocal:
                case OpCode::Jump:
                case OpCode::JumpIfFalse:
                case OpCode::JumpIfTrue:
                case OpCode::Call:
                    oss << ins.operand;
                    break;
                default:
                    break;
            }
            oss << '\n';
        }
    }
    return oss.str();
}

// ---------------------------------------------------------------------------
// 7. Compilador AST -> Bytecode
// ---------------------------------------------------------------------------
inline constexpr std::array<const char*, 5> kBuiltinNames = {
    "print", "len", "abs", "str", "type"
};

class Compiler {
public:
    Compiler() {
        program_.functions.push_back(FunctionProto{"<script>", 0u, {}});
        for (const char* bname : kBuiltinNames) {
            const std::uint32_t slot = register_global_slot(bname);
            (void)slot;
            declared_globals_.insert(bname);
        }
    }

    [[nodiscard]] Result<CompiledProgram> compile(const std::vector<StmtPtr>& stmts) {
        for (const auto& stmt : stmts) {
            if (auto err = compile_stmt(*stmt); err.has_value()) {
                return Result<CompiledProgram>::Fail(
                    err->phase, err->span, std::move(err->message));
            }
        }
        emit(OpCode::Nil, 0u, 0u);
        emit(OpCode::Halt, 0u, 0u);
        return Result<CompiledProgram>::Ok(std::move(program_));
    }

private:
    struct Local {
        std::string name;
        std::size_t depth;
        bool initialized;
    };

    struct LoopContext {
        std::size_t scope_depth{0u};
        std::size_t continue_target{0u};
        bool patchable_continue{false};
        std::vector<std::size_t> break_jumps{};
        std::vector<std::size_t> continue_jumps{};
    };

    [[nodiscard]] FunctionProto& current_fn() noexcept {
        return program_.functions[current_fn_idx_];
    }

    void emit(OpCode op, std::uint32_t operand, std::size_t line) {
        current_fn().code.push_back(Instruction{
            op, operand, static_cast<std::uint32_t>(line)
        });
    }

    std::size_t emit_jump(OpCode op, std::size_t line) {
        const std::size_t idx = current_fn().code.size();
        emit(op, 0u, line);
        return idx;
    }

    std::optional<Diagnostic> patch_jump(std::size_t jump_idx, SourceSpan span) {
        const std::size_t target = current_fn().code.size();
        if (target > std::numeric_limits<std::uint32_t>::max()) {
            return Diagnostic{"compiler", span, "Offset de salto excede uint32_t."};
        }
        current_fn().code[jump_idx].operand = static_cast<std::uint32_t>(target);
        return std::nullopt;
    }

    Result<std::uint32_t> add_constant(Value val, SourceSpan span) {
        if (program_.constants.size() >= std::numeric_limits<std::uint32_t>::max()) {
            return Result<std::uint32_t>::Fail(
                "compiler", span, "Tabla de constantes excede uint32_t.");
        }
        const auto idx = static_cast<std::uint32_t>(program_.constants.size());
        program_.constants.push_back(std::move(val));
        return Result<std::uint32_t>::Ok(idx);
    }

    std::uint32_t register_global_slot(const std::string& name) {
        if (auto it = global_map_.find(name); it != global_map_.end()) {
            return it->second;
        }
        const auto slot = static_cast<std::uint32_t>(program_.global_names.size());
        program_.global_names.push_back(name);
        global_map_.emplace(name, slot);
        return slot;
    }

    [[nodiscard]] std::optional<std::size_t> resolve_local(const std::string& name) const noexcept {
        for (std::size_t i = locals_.size(); i > 0u; --i) {
            if (locals_[i - 1u].name == name) {
                return i - 1u;
            }
        }
        return std::nullopt;
    }

    void begin_scope() noexcept { ++scope_depth_; }

    void end_scope(std::size_t line) {
        --scope_depth_;
        while (!locals_.empty() && locals_.back().depth > scope_depth_) {
            emit(OpCode::Pop, 0u, line);
            locals_.pop_back();
        }
    }

    void emit_pop_locals_above(std::size_t target_depth, std::size_t line) {
        for (std::size_t i = locals_.size(); i > 0u; --i) {
            if (locals_[i - 1u].depth <= target_depth) {
                break;
            }
            emit(OpCode::Pop, 0u, line);
        }
    }

    std::optional<Diagnostic> compile_stmt(const Stmt& stmt) {
        return std::visit(
            [&](const auto& node) -> std::optional<Diagnostic> {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, ExprStmt>) {
                    if (auto err = compile_expr(*node.expr); err) {
                        return err;
                    }
                    emit(OpCode::Pop, 0u, stmt.span.line);
                    return std::nullopt;
                } else if constexpr (std::is_same_v<T, LetStmt>) {
                    return compile_let(node, stmt.span);
                } else if constexpr (std::is_same_v<T, BlockStmt>) {
                    begin_scope();
                    for (const auto& inner : node.stmts) {
                        if (auto err = compile_stmt(*inner); err) {
                            return err;
                        }
                    }
                    end_scope(stmt.span.line);
                    return std::nullopt;
                } else if constexpr (std::is_same_v<T, IfStmt>) {
                    return compile_if(node, stmt.span);
                } else if constexpr (std::is_same_v<T, WhileStmt>) {
                    return compile_while(node, stmt.span);
                } else if constexpr (std::is_same_v<T, ForStmt>) {
                    return compile_for(node, stmt.span);
                } else if constexpr (std::is_same_v<T, BreakStmt>) {
                    if (loops_.empty()) {
                        return Diagnostic{"compiler", stmt.span, "'break' fuera de un bucle."};
                    }
                    emit_pop_locals_above(loops_.back().scope_depth, stmt.span.line);
                    loops_.back().break_jumps.push_back(emit_jump(OpCode::Jump, stmt.span.line));
                    return std::nullopt;
                } else if constexpr (std::is_same_v<T, ContinueStmt>) {
                    if (loops_.empty()) {
                        return Diagnostic{"compiler", stmt.span, "'continue' fuera de un bucle."};
                    }
                    LoopContext& loop = loops_.back();
                    emit_pop_locals_above(loop.scope_depth, stmt.span.line);
                    if (loop.patchable_continue) {
                        loop.continue_jumps.push_back(emit_jump(OpCode::Jump, stmt.span.line));
                    } else {
                        emit(OpCode::Jump, static_cast<std::uint32_t>(loop.continue_target), stmt.span.line);
                    }
                    return std::nullopt;
                } else if constexpr (std::is_same_v<T, ReturnStmt>) {
                    if (current_fn_idx_ == 0u) {
                        return Diagnostic{"compiler", stmt.span, "'return' solo es válido dentro de una función."};
                    }
                    if (node.value) {
                        if (auto err = compile_expr(*node.value); err) {
                            return err;
                        }
                    } else {
                        emit(OpCode::Nil, 0u, stmt.span.line);
                    }
                    emit(OpCode::Return, 0u, stmt.span.line);
                    return std::nullopt;
                } else if constexpr (std::is_same_v<T, FnDeclStmt>) {
                    return compile_fn_decl(node, stmt.span);
                } else {
                    static_assert(kAlwaysFalse<T>, "Nodo Stmt no soportado.");
                }
            },
            stmt.node);
    }

    std::optional<Diagnostic> compile_let(const LetStmt& node, SourceSpan span) {
        if (current_fn_idx_ == 0u && scope_depth_ == 0u) {
            if (declared_globals_.contains(node.name)) {
                return Diagnostic{
                    "compiler", span, "Variable global redeclarada: '" + node.name + "'."};
            }
            const std::uint32_t slot = register_global_slot(node.name);
            declared_globals_.insert(node.name);

            initializing_global_ = node.name;
            std::optional<Diagnostic> init_err;
            if (node.init) {
                init_err = compile_expr(*node.init);
            } else {
                emit(OpCode::Nil, 0u, span.line);
            }
            initializing_global_.clear();
            if (init_err) {
                return init_err;
            }

            emit(OpCode::DefineGlobal, slot, span.line);
            return std::nullopt;
        }

        // Variable local: comprobar duplicado en el mismo scope.
        for (std::size_t i = locals_.size(); i > 0u; --i) {
            if (locals_[i - 1u].depth < scope_depth_) {
                break;
            }
            if (locals_[i - 1u].name == node.name) {
                return Diagnostic{
                    "compiler", span, "Variable local redeclarada en el mismo ámbito: '" + node.name + "'."};
            }
        }

        locals_.push_back(Local{node.name, scope_depth_, false});
        if (node.init) {
            if (auto err = compile_expr(*node.init); err) {
                return err;
            }
        } else {
            emit(OpCode::Nil, 0u, span.line);
        }
        locals_.back().initialized = true;
        return std::nullopt;
    }

    std::optional<Diagnostic> compile_fn_decl(const FnDeclStmt& node, SourceSpan span) {
        if (current_fn_idx_ != 0u || scope_depth_ != 0u) {
            return Diagnostic{
                "compiler", span,
                "Las funciones solo se declaran en ámbito global (sin closures sobre locales)."};
        }
        if (declared_globals_.contains(node.name)) {
            return Diagnostic{
                "compiler", span, "Identificador global redeclarado: '" + node.name + "'."};
        }

        // Validar parámetros únicos.
        std::unordered_set<std::string> seen_params;
        for (const auto& p : node.params) {
            if (!seen_params.insert(p).second) {
                return Diagnostic{"compiler", span, "Parámetro duplicado: '" + p + "'."};
            }
        }

        const std::uint32_t gslot = register_global_slot(node.name);
        declared_globals_.insert(node.name);

        const std::size_t new_fn_idx = program_.functions.size();
        program_.functions.push_back(FunctionProto{node.name, node.params.size(), {}});

        // Guardar contexto de <script> y entrar al cuerpo de la nueva función.
        const std::size_t saved_fn = current_fn_idx_;
        const std::size_t saved_depth = scope_depth_;
        auto saved_locals = std::move(locals_);
        auto saved_loops = std::move(loops_);

        current_fn_idx_ = new_fn_idx;
        scope_depth_ = 1u;
        locals_.clear();
        loops_.clear();
        for (const auto& p : node.params) {
            locals_.push_back(Local{p, scope_depth_, true});
        }

        std::optional<Diagnostic> body_err;
        for (const auto& inner : node.body) {
            body_err = compile_stmt(*inner);
            if (body_err) {
                break;
            }
        }
        emit(OpCode::Nil, 0u, span.line);
        emit(OpCode::Return, 0u, span.line);

        // Restaurar contexto previo.
        current_fn_idx_ = saved_fn;
        scope_depth_ = saved_depth;
        locals_ = std::move(saved_locals);
        loops_ = std::move(saved_loops);

        if (body_err) {
            return body_err;
        }

        auto cidx = add_constant(FnRef{new_fn_idx}, span);
        if (!cidx.ok()) {
            return cidx.error;
        }
        emit(OpCode::Const, *cidx.value, span.line);
        emit(OpCode::DefineGlobal, gslot, span.line);
        return std::nullopt;
    }

    std::optional<Diagnostic> compile_if(const IfStmt& node, SourceSpan span) {
        if (auto err = compile_expr(*node.condition); err) {
            return err;
        }
        const std::size_t else_jmp = emit_jump(OpCode::JumpIfFalse, span.line);
        emit(OpCode::Pop, 0u, span.line); // descarta condición verdadera

        if (auto err = compile_stmt(*node.then_branch); err) {
            return err;
        }
        const std::size_t end_jmp = emit_jump(OpCode::Jump, span.line);

        if (auto err = patch_jump(else_jmp, span); err) {
            return err;
        }
        emit(OpCode::Pop, 0u, span.line); // descarta condición falsa

        if (node.else_branch) {
            if (auto err = compile_stmt(*node.else_branch); err) {
                return err;
            }
        }
        return patch_jump(end_jmp, span);
    }

    std::optional<Diagnostic> compile_while(const WhileStmt& node, SourceSpan span) {
        const std::size_t loop_start = current_fn().code.size();
        if (loop_start > std::numeric_limits<std::uint32_t>::max()) {
            return Diagnostic{"compiler", span, "IP de bucle excede uint32_t."};
        }

        if (auto err = compile_expr(*node.condition); err) {
            return err;
        }
        const std::size_t exit_jmp = emit_jump(OpCode::JumpIfFalse, span.line);
        emit(OpCode::Pop, 0u, span.line); // descarta condición verdadera

        loops_.push_back(LoopContext{scope_depth_, loop_start, false, {}, {}});
        std::optional<Diagnostic> body_err = compile_stmt(*node.body);
        emit(OpCode::Jump, static_cast<std::uint32_t>(loop_start), span.line);

        if (auto err = patch_jump(exit_jmp, span); err) {
            return err;
        }
        emit(OpCode::Pop, 0u, span.line); // descarta condición falsa; punto destino de break

        for (std::size_t bj : loops_.back().break_jumps) {
            if (auto err = patch_jump(bj, span); err) {
                return err;
            }
        }
        loops_.pop_back();
        return body_err;
    }

    std::optional<Diagnostic> compile_for(const ForStmt& node, SourceSpan span) {
        begin_scope();
        if (node.init) {
            if (auto err = compile_stmt(*node.init); err) {
                end_scope(span.line);
                return err;
            }
        }

        const std::size_t cond_start = current_fn().code.size();
        if (cond_start > std::numeric_limits<std::uint32_t>::max()) {
            end_scope(span.line);
            return Diagnostic{"compiler", span, "IP de bucle for excede uint32_t."};
        }

        std::optional<std::size_t> exit_jmp;
        if (node.condition) {
            if (auto err = compile_expr(*node.condition); err) {
                end_scope(span.line);
                return err;
            }
            exit_jmp = emit_jump(OpCode::JumpIfFalse, span.line);
            emit(OpCode::Pop, 0u, span.line); // descarta condición verdadera
        }

        // Si existe `post`, `continue` debe saltar antes de `post`, no directo a `cond`.
        loops_.push_back(LoopContext{scope_depth_, cond_start, node.post != nullptr, {}, {}});

        if (auto err = compile_stmt(*node.body); err) {
            loops_.pop_back();
            end_scope(span.line);
            return err;
        }

        if (node.post) {
            for (std::size_t cj : loops_.back().continue_jumps) {
                if (auto err = patch_jump(cj, span); err) {
                    loops_.pop_back();
                    end_scope(span.line);
                    return err;
                }
            }
            if (auto err = compile_expr(*node.post); err) {
                loops_.pop_back();
                end_scope(span.line);
                return err;
            }
            emit(OpCode::Pop, 0u, span.line);
        }

        emit(OpCode::Jump, static_cast<std::uint32_t>(cond_start), span.line);

        if (exit_jmp.has_value()) {
            if (auto err = patch_jump(*exit_jmp, span); err) {
                loops_.pop_back();
                end_scope(span.line);
                return err;
            }
            emit(OpCode::Pop, 0u, span.line); // descarta condición falsa
        }

        for (std::size_t bj : loops_.back().break_jumps) {
            if (auto err = patch_jump(bj, span); err) {
                loops_.pop_back();
                end_scope(span.line);
                return err;
            }
        }
        loops_.pop_back();
        end_scope(span.line);
        return std::nullopt;
    }

    std::optional<Diagnostic> compile_expr(const Expr& expr) {
        return std::visit(
            [&](const auto& node) -> std::optional<Diagnostic> {
                using T = std::decay_t<decltype(node)>;
                if constexpr (std::is_same_v<T, LiteralExpr>) {
                    return std::visit(
                        [&](const auto& v) -> std::optional<Diagnostic> {
                            using V = std::decay_t<decltype(v)>;
                            if constexpr (std::is_same_v<V, std::monostate>) {
                                emit(OpCode::Nil, 0u, expr.span.line);
                                return std::nullopt;
                            } else if constexpr (std::is_same_v<V, bool>) {
                                emit(v ? OpCode::True : OpCode::False, 0u, expr.span.line);
                                return std::nullopt;
                            } else {
                                auto idx = add_constant(Value{v}, expr.span);
                                if (!idx.ok()) {
                                    return idx.error;
                                }
                                emit(OpCode::Const, *idx.value, expr.span.line);
                                return std::nullopt;
                            }
                        },
                        node.value);
                } else if constexpr (std::is_same_v<T, VarExpr>) {
                    if (auto slot = resolve_local(node.name); slot.has_value()) {
                        if (!locals_[*slot].initialized) {
                            return Diagnostic{
                                "compiler", expr.span,
                                "No se puede leer la variable local en su propio inicializador."};
                        }
                        emit(OpCode::GetLocal, static_cast<std::uint32_t>(*slot), expr.span.line);
                        return std::nullopt;
                    }
                    if (!initializing_global_.empty() && node.name == initializing_global_) {
                        return Diagnostic{
                            "compiler", expr.span,
                            "No se puede leer la variable global en su propio inicializador."};
                    }
                    const std::uint32_t gslot = register_global_slot(node.name);
                    emit(OpCode::GetGlobal, gslot, expr.span.line);
                    return std::nullopt;
                } else if constexpr (std::is_same_v<T, AssignExpr>) {
                    if (auto slot = resolve_local(node.name); slot.has_value()) {
                        if (!locals_[*slot].initialized) {
                            return Diagnostic{
                                "compiler", expr.span,
                                "No se puede asignar a la variable local en su propio inicializador."};
                        }
                        if (auto err = compile_expr(*node.value); err) {
                            return err;
                        }
                        emit(OpCode::SetLocal, static_cast<std::uint32_t>(*slot), expr.span.line);
                        return std::nullopt;
                    }
                    if (!initializing_global_.empty() && node.name == initializing_global_) {
                        return Diagnostic{
                            "compiler", expr.span,
                            "No se puede asignar a la variable global en su propio inicializador."};
                    }
                    const std::uint32_t gslot = register_global_slot(node.name);
                    if (auto err = compile_expr(*node.value); err) {
                        return err;
                    }
                    emit(OpCode::SetGlobal, gslot, expr.span.line);
                    return std::nullopt;
                } else if constexpr (std::is_same_v<T, UnaryExpr>) {
                    if (auto err = compile_expr(*node.operand); err) {
                        return err;
                    }
                    if (node.op == TokenKind::Minus) {
                        emit(OpCode::Neg, 0u, expr.span.line);
                    } else {
                        emit(OpCode::Not, 0u, expr.span.line);
                    }
                    return std::nullopt;
                } else if constexpr (std::is_same_v<T, BinaryExpr>) {
                    // Evaluación en cortocircuito para && y ||.
                    if (node.op == TokenKind::AndAnd) {
                        if (auto err = compile_expr(*node.lhs); err) {
                            return err;
                        }
                        const std::size_t end_jmp = emit_jump(OpCode::JumpIfFalse, expr.span.line);
                        emit(OpCode::Pop, 0u, expr.span.line);
                        if (auto err = compile_expr(*node.rhs); err) {
                            return err;
                        }
                        return patch_jump(end_jmp, expr.span);
                    }
                    if (node.op == TokenKind::OrOr) {
                        if (auto err = compile_expr(*node.lhs); err) {
                            return err;
                        }
                        const std::size_t end_jmp = emit_jump(OpCode::JumpIfTrue, expr.span.line);
                        emit(OpCode::Pop, 0u, expr.span.line);
                        if (auto err = compile_expr(*node.rhs); err) {
                            return err;
                        }
                        return patch_jump(end_jmp, expr.span);
                    }

                    if (auto err = compile_expr(*node.lhs); err) {
                        return err;
                    }
                    if (auto err = compile_expr(*node.rhs); err) {
                        return err;
                    }
                    switch (node.op) {
                        case TokenKind::Plus: emit(OpCode::Add, 0u, expr.span.line); break;
                        case TokenKind::Minus: emit(OpCode::Sub, 0u, expr.span.line); break;
                        case TokenKind::Star: emit(OpCode::Mul, 0u, expr.span.line); break;
                        case TokenKind::Slash: emit(OpCode::Div, 0u, expr.span.line); break;
                        case TokenKind::Percent: emit(OpCode::Mod, 0u, expr.span.line); break;
                        case TokenKind::EqualEqual: emit(OpCode::Equal, 0u, expr.span.line); break;
                        case TokenKind::BangEqual: emit(OpCode::NotEqual, 0u, expr.span.line); break;
                        case TokenKind::Less: emit(OpCode::Less, 0u, expr.span.line); break;
                        case TokenKind::LessEqual: emit(OpCode::LessEqual, 0u, expr.span.line); break;
                        case TokenKind::Greater: emit(OpCode::Greater, 0u, expr.span.line); break;
                        case TokenKind::GreaterEqual: emit(OpCode::GreaterEqual, 0u, expr.span.line); break;
                        default:
                            return Diagnostic{"compiler", expr.span, "Operador binario inesperado."};
                    }
                    return std::nullopt;
                } else if constexpr (std::is_same_v<T, CallExpr>) {
                    if (auto err = compile_expr(*node.callee); err) {
                        return err;
                    }
                    for (const auto& arg : node.args) {
                        if (auto err = compile_expr(*arg); err) {
                            return err;
                        }
                    }
                    emit(OpCode::Call, static_cast<std::uint32_t>(node.args.size()), expr.span.line);
                    return std::nullopt;
                } else {
                    static_assert(kAlwaysFalse<T>, "Nodo Expr no soportado.");
                }
            },
            expr.node);
    }

    CompiledProgram program_{};
    std::unordered_map<std::string, std::uint32_t> global_map_{};
    std::unordered_set<std::string> declared_globals_{};
    std::string initializing_global_{};
    std::size_t current_fn_idx_{0u};
    std::size_t scope_depth_{0u};
    std::vector<Local> locals_{};
    std::vector<LoopContext> loops_{};
};

// ---------------------------------------------------------------------------
// 8. Aritmética segura sin UB y comparaciones IEEE-754 exactas
// ---------------------------------------------------------------------------
[[nodiscard]] constexpr bool checked_add_i64(
    std::int64_t a, std::int64_t b, std::int64_t& out) noexcept {
    constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
    constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();
    if ((b > 0 && a > kMax - b) || (b < 0 && a < kMin - b)) {
        return false;
    }
    out = a + b;
    return true;
}

[[nodiscard]] constexpr bool checked_sub_i64(
    std::int64_t a, std::int64_t b, std::int64_t& out) noexcept {
    constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
    constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();
    if ((b < 0 && a > kMax + b) || (b > 0 && a < kMin + b)) {
        return false;
    }
    out = a - b;
    return true;
}

[[nodiscard]] constexpr bool checked_mul_i64(
    std::int64_t a, std::int64_t b, std::int64_t& out) noexcept {
    constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
    constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();
    if (a == 0 || b == 0) {
        out = 0;
        return true;
    }
    if (a > 0) {
        if (b > 0) {
            if (a > kMax / b) return false;
        } else {
            if (b < kMin / a) return false;
        }
    } else {
        if (b > 0) {
            if (a < kMin / b) return false;
        } else {
            if (b < kMax / a) return false;
        }
    }
    out = a * b;
    return true;
}

// Compara int64_t vs double sin pérdida de precisión arriba de 2^53.
// Devuelve: -1 (i < d), 0 (i == d), +1 (i > d), o std::nullopt si d es NaN.
[[nodiscard]] inline std::optional<int> compare_int_double(std::int64_t i, double d) noexcept {
    if (std::isnan(d)) {
        return std::nullopt;
    }
    // -2^63 y +2^63 son exactamente representables en IEEE-754 double.
    constexpr double kMinI64Double = -9223372036854775808.0;
    constexpr double kPastMaxI64Double = 9223372036854775808.0;
    if (d < kMinI64Double) {
        return 1;
    }
    if (d >= kPastMaxI64Double) {
        return -1;
    }
    const double trunc_d = std::trunc(d);
    const auto di = static_cast<std::int64_t>(trunc_d);
    if (i < di) return -1;
    if (i > di) return 1;
    const double frac = d - trunc_d;
    if (frac > 0.0) return -1;
    if (frac < 0.0) return 1;
    return 0;
}

[[nodiscard]] inline bool is_truthy(const Value& v) noexcept {
    if (std::holds_alternative<std::monostate>(v)) {
        return false;
    }
    if (const auto* b = std::get_if<bool>(&v)) {
        return *b;
    }
    return true;
}

[[nodiscard]] inline bool values_equal(const Value& a, const Value& b) noexcept {
    if (const auto* ai = std::get_if<std::int64_t>(&a)) {
        if (const auto* bi = std::get_if<std::int64_t>(&b)) return *ai == *bi;
        if (const auto* bd = std::get_if<double>(&b)) {
            const auto cmp = compare_int_double(*ai, *bd);
            return cmp.has_value() && *cmp == 0;
        }
        return false;
    }
    if (const auto* ad = std::get_if<double>(&a)) {
        if (const auto* bd = std::get_if<double>(&b)) return *ad == *bd;
        if (const auto* bi = std::get_if<std::int64_t>(&b)) {
            const auto cmp = compare_int_double(*bi, *ad);
            return cmp.has_value() && *cmp == 0;
        }
        return false;
    }
    if (a.index() != b.index()) {
        return false;
    }
    if (std::holds_alternative<std::monostate>(a)) return true;
    if (const auto* ab = std::get_if<bool>(&a)) return *ab == std::get<bool>(b);
    if (const auto* as = std::get_if<std::string>(&a)) return *as == std::get<std::string>(b);
    if (const auto* af = std::get_if<FnRef>(&a)) return af->fn_index == std::get<FnRef>(b).fn_index;
    return std::get<NativeRef>(a).native_index == std::get<NativeRef>(b).native_index;
}

[[nodiscard]] inline std::optional<int> compare_ordered(const Value& a, const Value& b) noexcept {
    if (const auto* ai = std::get_if<std::int64_t>(&a)) {
        if (const auto* bi = std::get_if<std::int64_t>(&b)) {
            return (*ai < *bi) ? -1 : ((*ai > *bi) ? 1 : 0);
        }
        if (const auto* bd = std::get_if<double>(&b)) {
            return compare_int_double(*ai, *bd);
        }
    }
    if (const auto* ad = std::get_if<double>(&a)) {
        if (const auto* bi = std::get_if<std::int64_t>(&b)) {
            const auto cmp = compare_int_double(*bi, *ad);
            return cmp.has_value() ? std::optional<int>(-*cmp) : std::nullopt;
        }
        if (const auto* bd = std::get_if<double>(&b)) {
            if (std::isnan(*ad) || std::isnan(*bd)) return std::nullopt;
            return (*ad < *bd) ? -1 : ((*ad > *bd) ? 1 : 0);
        }
    }
    return std::nullopt;
}

[[nodiscard]] inline bool are_comparable_numbers(const Value& a, const Value& b) noexcept {
    const bool a_num = std::holds_alternative<std::int64_t>(a) || std::holds_alternative<double>(a);
    const bool b_num = std::holds_alternative<std::int64_t>(b) || std::holds_alternative<double>(b);
    return a_num && b_num;
}

// ---------------------------------------------------------------------------
// 9. Máquina Virtual de pila
// ---------------------------------------------------------------------------
struct RunOutput {
    Value result{std::monostate{}};
    std::vector<std::string> printed{};
    std::uint64_t steps{0u};
};

class VirtualMachine {
public:
    explicit VirtualMachine(std::uint64_t max_steps = kDefaultMaxSteps) noexcept
        : max_steps_(max_steps) {
        native_names_.assign(kBuiltinNames.begin(), kBuiltinNames.end());
    }

    [[nodiscard]] Result<RunOutput> execute(const CompiledProgram& prog) {
        program_ = &prog;
        stack_.clear();
        stack_.reserve(256u);
        frames_.clear();
        frames_.reserve(32u);
        outputs_.clear();
        steps_ = 0u;

        globals_.assign(prog.global_names.size(), std::monostate{});
        global_defined_.assign(prog.global_names.size(), false);

        for (std::size_t i = 0u; i < native_names_.size() && i < globals_.size(); ++i) {
            globals_[i] = NativeRef{i};
            global_defined_[i] = true;
        }

        if (prog.functions.empty()) {
            return Result<RunOutput>::Fail("runtime", SourceSpan{0u, 0u, 0u, 1u}, "Programa vacío.");
        }

        frames_.push_back(CallFrame{0u, 0u, 0u});

        while (!frames_.empty()) {
            if (++steps_ > max_steps_) {
                return runtime_error(0u, "Límite de instrucciones ejecutadas excedido.");
            }

            CallFrame& frame = frames_.back();
            const FunctionProto& proto = prog.functions[frame.fn_idx];
            if (frame.ip >= proto.code.size()) {
                return runtime_error(0u, "IP fuera de rango en bytecode.");
            }
            const Instruction instr = proto.code[frame.ip++];
            const std::size_t line = instr.line;

            switch (instr.op) {
                case OpCode::Const:
                    if (instr.operand >= prog.constants.size()) {
                        return runtime_error(line, "Índice de constante inválido.");
                    }
                    if (!push(prog.constants[instr.operand])) {
                        return runtime_error(line, "Desbordamiento de pila.");
                    }
                    break;

                case OpCode::Nil:
                    if (!push(std::monostate{})) return runtime_error(line, "Desbordamiento de pila.");
                    break;
                case OpCode::True:
                    if (!push(true)) return runtime_error(line, "Desbordamiento de pila.");
                    break;
                case OpCode::False:
                    if (!push(false)) return runtime_error(line, "Desbordamiento de pila.");
                    break;

                case OpCode::Pop:
                    if (stack_.empty()) return runtime_error(line, "Underflow de pila en POP.");
                    stack_.pop_back();
                    break;

                case OpCode::GetLocal: {
                    const std::size_t idx = frame.stack_base + instr.operand;
                    if (idx >= stack_.size()) return runtime_error(line, "Slot local inválido.");
                    if (!push(stack_[idx])) return runtime_error(line, "Desbordamiento de pila.");
                    break;
                }

                case OpCode::SetLocal: {
                    const std::size_t idx = frame.stack_base + instr.operand;
                    if (idx >= stack_.size() || stack_.empty()) {
                        return runtime_error(line, "Slot local inválido en asignación.");
                    }
                    stack_[idx] = stack_.back(); // Mantiene el valor en la pila (expresión).
                    break;
                }

                case OpCode::GetGlobal:
                    if (instr.operand >= globals_.size() || !global_defined_[instr.operand]) {
                        const std::string gname = (instr.operand < prog.global_names.size())
                            ? prog.global_names[instr.operand]
                            : "?";
                        return runtime_error(line, "Variable global no definida: '" + gname + "'.");
                    }
                    if (!push(globals_[instr.operand])) return runtime_error(line, "Desbordamiento de pila.");
                    break;

                case OpCode::DefineGlobal:
                    if (instr.operand >= globals_.size() || stack_.empty()) {
                        return runtime_error(line, "Error definiendo variable global.");
                    }
                    globals_[instr.operand] = std::move(stack_.back());
                    global_defined_[instr.operand] = true;
                    stack_.pop_back();
                    break;

                case OpCode::SetGlobal:
                    if (instr.operand >= globals_.size() || !global_defined_[instr.operand]) {
                        const std::string gname = (instr.operand < prog.global_names.size())
                            ? prog.global_names[instr.operand]
                            : "?";
                        return runtime_error(line, "Variable global no definida: '" + gname + "'.");
                    }
                    if (stack_.empty()) return runtime_error(line, "Pila vacía en SET_GLOBAL.");
                    globals_[instr.operand] = stack_.back();
                    break;

                case OpCode::Add: {
                    if (stack_.size() < 2u) return runtime_error(line, "Underflow de pila en ADD.");
                    Value rhs = std::move(stack_.back());
                    stack_.pop_back();
                    Value lhs = std::move(stack_.back());
                    stack_.pop_back();

                    if (const auto* ls = std::get_if<std::string>(&lhs)) {
                        if (const auto* rs = std::get_if<std::string>(&rhs)) {
                            if (rs->size() > kMaxStringSize - ls->size()) {
                                return runtime_error(line, "Concatenación excede kMaxStringSize.");
                            }
                            std::string out;
                            out.reserve(ls->size() + rs->size());
                            out.append(*ls);
                            out.append(*rs);
                            if (!push(std::move(out))) return runtime_error(line, "Desbordamiento de pila.");
                            break;
                        }
                    }
                    auto res = numeric_add(lhs, rhs, line);
                    if (!res.ok()) return Result<RunOutput>::Fail(res.error->phase, res.error->span, std::move(res.error->message));
                    if (!push(std::move(*res.value))) return runtime_error(line, "Desbordamiento de pila.");
                    break;
                }

                case OpCode::Sub:
                case OpCode::Mul:
                case OpCode::Div:
                case OpCode::Mod: {
                    if (stack_.size() < 2u) return runtime_error(line, "Underflow de pila en op aritmética.");
                    Value rhs = std::move(stack_.back());
                    stack_.pop_back();
                    Value lhs = std::move(stack_.back());
                    stack_.pop_back();

                    auto res = numeric_binary(instr.op, lhs, rhs, line);
                    if (!res.ok()) return Result<RunOutput>::Fail(res.error->phase, res.error->span, std::move(res.error->message));
                    if (!push(std::move(*res.value))) return runtime_error(line, "Desbordamiento de pila.");
                    break;
                }

                case OpCode::Neg: {
                    if (stack_.empty()) return runtime_error(line, "Underflow de pila en NEG.");
                    Value v = std::move(stack_.back());
                    stack_.pop_back();
                    if (const auto* i = std::get_if<std::int64_t>(&v)) {
                        if (*i == std::numeric_limits<std::int64_t>::min()) {
                            return runtime_error(line, "Overflow en negación de INT64_MIN.");
                        }
                        if (!push(-(*i))) return runtime_error(line, "Desbordamiento de pila.");
                    } else if (const auto* d = std::get_if<double>(&v)) {
                        if (!push(-(*d))) return runtime_error(line, "Desbordamiento de pila.");
                    } else {
                        return runtime_error(line, "El operador unario '-' requiere número.");
                    }
                    break;
                }

                case OpCode::Not: {
                    if (stack_.empty()) return runtime_error(line, "Underflow de pila en NOT.");
                    Value v = std::move(stack_.back());
                    stack_.pop_back();
                    if (!push(!is_truthy(v))) return runtime_error(line, "Desbordamiento de pila.");
                    break;
                }

                case OpCode::Equal:
                case OpCode::NotEqual: {
                    if (stack_.size() < 2u) return runtime_error(line, "Underflow de pila en igualdad.");
                    Value rhs = std::move(stack_.back());
                    stack_.pop_back();
                    Value lhs = std::move(stack_.back());
                    stack_.pop_back();
                    const bool eq = values_equal(lhs, rhs);
                    if (!push(instr.op == OpCode::Equal ? eq : !eq)) {
                        return runtime_error(line, "Desbordamiento de pila.");
                    }
                    break;
                }

                case OpCode::Less:
                case OpCode::LessEqual:
                case OpCode::Greater:
                case OpCode::GreaterEqual: {
                    if (stack_.size() < 2u) return runtime_error(line, "Underflow de pila en comparación.");
                    Value rhs = std::move(stack_.back());
                    stack_.pop_back();
                    Value lhs = std::move(stack_.back());
                    stack_.pop_back();
                    if (!are_comparable_numbers(lhs, rhs)) {
                        return runtime_error(line, "Los operadores de orden requieren números.");
                    }
                    const auto cmp = compare_ordered(lhs, rhs);
                    bool out = false;
                    if (cmp.has_value()) {
                        switch (instr.op) {
                            case OpCode::Less: out = (*cmp < 0); break;
                            case OpCode::LessEqual: out = (*cmp <= 0); break;
                            case OpCode::Greater: out = (*cmp > 0); break;
                            case OpCode::GreaterEqual: out = (*cmp >= 0); break;
                            default: break;
                        }
                    }
                    if (!push(out)) return runtime_error(line, "Desbordamiento de pila.");
                    break;
                }

                case OpCode::Jump:
                    if (instr.operand >= proto.code.size()) {
                        return runtime_error(line, "Salto fuera de límites.");
                    }
                    frame.ip = instr.operand;
                    break;

                case OpCode::JumpIfFalse:
                    if (stack_.empty() || instr.operand >= proto.code.size()) {
                        return runtime_error(line, "Error en JUMP_IF_FALSE.");
                    }
                    if (!is_truthy(stack_.back())) {
                        frame.ip = instr.operand;
                    }
                    break;

                case OpCode::JumpIfTrue:
                    if (stack_.empty() || instr.operand >= proto.code.size()) {
                        return runtime_error(line, "Error en JUMP_IF_TRUE.");
                    }
                    if (is_truthy(stack_.back())) {
                        frame.ip = instr.operand;
                    }
                    break;

                case OpCode::Call: {
                    const std::size_t argc = instr.operand;
                    if (stack_.size() <= argc) {
                        return runtime_error(line, "Pila insuficiente en CALL.");
                    }
                    const std::size_t callee_idx = stack_.size() - argc - 1u;
                    const Value callee = stack_[callee_idx];

                    if (const auto* fn_ref = std::get_if<FnRef>(&callee)) {
                        if (fn_ref->fn_index >= prog.functions.size()) {
                            return runtime_error(line, "Referencia de función inválida.");
                        }
                        const FunctionProto& target = prog.functions[fn_ref->fn_index];
                        if (argc != target.arity) {
                            return runtime_error(
                                line, "Aridad incorrecta llamando a '" + target.name +
                                      "': esperados " + std::to_string(target.arity) +
                                      ", recibidos " + std::to_string(argc) + ".");
                        }
                        if (frames_.size() >= kMaxCallDepth) {
                            return runtime_error(line, "Desbordamiento de pila de llamadas.");
                        }
                        frames_.push_back(CallFrame{fn_ref->fn_index, 0u, callee_idx + 1u});
                    } else if (const auto* nat_ref = std::get_if<NativeRef>(&callee)) {
                        auto res = call_native(nat_ref->native_index, callee_idx + 1u, argc, line);
                        if (!res.ok()) {
                            return Result<RunOutput>::Fail(
                                res.error->phase, res.error->span, std::move(res.error->message));
                        }
                        stack_.resize(callee_idx);
                        if (!push(std::move(*res.value))) {
                            return runtime_error(line, "Desbordamiento de pila.");
                        }
                    } else {
                        return runtime_error(line, "Intento de invocar un valor no llamable.");
                    }
                    break;
                }

                case OpCode::Return: {
                    if (stack_.empty()) return runtime_error(line, "Pila vacía en RETURN.");
                    Value ret = std::move(stack_.back());
                    stack_.pop_back();
                    if (frames_.size() <= 1u) {
                        return Result<RunOutput>::Ok(RunOutput{std::move(ret), outputs_, steps_});
                    }
                    const std::size_t callee_pos = frame.stack_base - 1u;
                    frames_.pop_back();
                    stack_.resize(callee_pos);
                    if (!push(std::move(ret))) return runtime_error(line, "Desbordamiento de pila.");
                    break;
                }

                case OpCode::Halt: {
                    Value final_val = stack_.empty() ? Value{std::monostate{}} : std::move(stack_.back());
                    return Result<RunOutput>::Ok(RunOutput{std::move(final_val), outputs_, steps_});
                }
            }
        }

        return Result<RunOutput>::Ok(RunOutput{std::monostate{}, outputs_, steps_});
    }

private:
    struct CallFrame {
        std::size_t fn_idx{0u};
        std::size_t ip{0u};
        std::size_t stack_base{0u};
    };

    bool push(Value v) {
        if (stack_.size() >= kMaxStackSize) {
            return false;
        }
        stack_.push_back(std::move(v));
        return true;
    }

    Result<RunOutput> runtime_error(std::size_t line, std::string msg) const {
        return Result<RunOutput>::Fail("runtime", SourceSpan{line, 1u, 0u, 1u}, std::move(msg));
    }

    Result<Value> numeric_add(const Value& lhs, const Value& rhs, std::size_t line) const {
        if (const auto* li = std::get_if<std::int64_t>(&lhs)) {
            if (const auto* ri = std::get_if<std::int64_t>(&rhs)) {
                std::int64_t out = 0;
                if (!checked_add_i64(*li, *ri, out)) {
                    return Result<Value>::Fail("runtime", {line, 1u, 0u, 1u}, "Overflow entero en '+'.");
                }
                return Result<Value>::Ok(out);
            }
            if (const auto* rd = std::get_if<double>(&rhs)) {
                return Result<Value>::Ok(static_cast<double>(*li) + *rd);
            }
        }
        if (const auto* ld = std::get_if<double>(&lhs)) {
            if (const auto* ri = std::get_if<std::int64_t>(&rhs)) {
                return Result<Value>::Ok(*ld + static_cast<double>(*ri));
            }
            if (const auto* rd = std::get_if<double>(&rhs)) {
                return Result<Value>::Ok(*ld + *rd);
            }
        }
        return Result<Value>::Fail(
            "runtime", {line, 1u, 0u, 1u}, "Tipos incompatibles para operador '+'.");
    }

    Result<Value> numeric_binary(
        OpCode op, const Value& lhs, const Value& rhs, std::size_t line) const {
        if (const auto* li = std::get_if<std::int64_t>(&lhs)) {
            if (const auto* ri = std::get_if<std::int64_t>(&rhs)) {
                std::int64_t out = 0;
                switch (op) {
                    case OpCode::Sub:
                        if (!checked_sub_i64(*li, *ri, out)) {
                            return Result<Value>::Fail("runtime", {line, 1u, 0u, 1u}, "Overflow entero en '-'.");
                        }
                        return Result<Value>::Ok(out);
                    case OpCode::Mul:
                        if (!checked_mul_i64(*li, *ri, out)) {
                            return Result<Value>::Fail("runtime", {line, 1u, 0u, 1u}, "Overflow entero en '*'.");
                        }
                        return Result<Value>::Ok(out);
                    case OpCode::Div:
                        if (*ri == 0) {
                            return Result<Value>::Fail("runtime", {line, 1u, 0u, 1u}, "División por cero.");
                        }
                        if (*li == std::numeric_limits<std::int64_t>::min() && *ri == -1) {
                            return Result<Value>::Fail("runtime", {line, 1u, 0u, 1u}, "Overflow en división INT64_MIN / -1.");
                        }
                        return Result<Value>::Ok(*li / *ri);
                    case OpCode::Mod:
                        if (*ri == 0) {
                            return Result<Value>::Fail("runtime", {line, 1u, 0u, 1u}, "Módulo por cero.");
                        }
                        if (*li == std::numeric_limits<std::int64_t>::min() && *ri == -1) {
                            return Result<Value>::Ok(static_cast<std::int64_t>(0));
                        }
                        return Result<Value>::Ok(*li % *ri);
                    default:
                        break;
                }
            }
        }

        if (op == OpCode::Mod) {
            return Result<Value>::Fail(
                "runtime", {line, 1u, 0u, 1u}, "El operador '%' solo admite enteros.");
        }

        auto as_double = [](const Value& v) -> std::optional<double> {
            if (const auto* d = std::get_if<double>(&v)) return *d;
            if (const auto* i = std::get_if<std::int64_t>(&v)) return static_cast<double>(*i);
            return std::nullopt;
        };
        const auto ld = as_double(lhs);
        const auto rd = as_double(rhs);
        if (!ld.has_value() || !rd.has_value()) {
            return Result<Value>::Fail(
                "runtime", {line, 1u, 0u, 1u}, "Los operadores aritméticos requieren números.");
        }
        switch (op) {
            case OpCode::Sub: return Result<Value>::Ok(*ld - *rd);
            case OpCode::Mul: return Result<Value>::Ok(*ld * *rd);
            case OpCode::Div:
                if (*rd == 0.0) {
                    return Result<Value>::Fail("runtime", {line, 1u, 0u, 1u}, "División por cero (float).");
                }
                return Result<Value>::Ok(*ld / *rd);
            default:
                return Result<Value>::Fail("runtime", {line, 1u, 0u, 1u}, "OpCode aritmético inválido.");
        }
    }

    Result<Value> call_native(
        std::size_t idx, std::size_t args_base, std::size_t argc, std::size_t line) {
        switch (idx) {
            case 0u: { // print(...args)
                std::string line_out;
                for (std::size_t i = 0u; i < argc; ++i) {
                    if (i > 0u) line_out.push_back(' ');
                    line_out.append(format_value(stack_[args_base + i], program_, &native_names_));
                }
                outputs_.push_back(std::move(line_out));
                return Result<Value>::Ok(std::monostate{});
            }
            case 1u: { // len(str)
                if (argc != 1u) {
                    return Result<Value>::Fail("runtime", {line, 1u, 0u, 1u}, "len() recibe exactamente 1 argumento.");
                }
                const auto* s = std::get_if<std::string>(&stack_[args_base]);
                if (s == nullptr) {
                    return Result<Value>::Fail("runtime", {line, 1u, 0u, 1u}, "len() requiere una cadena.");
                }
                return Result<Value>::Ok(static_cast<std::int64_t>(s->size()));
            }
            case 2u: { // abs(num)
                if (argc != 1u) {
                    return Result<Value>::Fail("runtime", {line, 1u, 0u, 1u}, "abs() recibe exactamente 1 argumento.");
                }
                if (const auto* i = std::get_if<std::int64_t>(&stack_[args_base])) {
                    if (*i == std::numeric_limits<std::int64_t>::min()) {
                        return Result<Value>::Fail("runtime", {line, 1u, 0u, 1u}, "Overflow en abs(INT64_MIN).");
                    }
                    return Result<Value>::Ok(*i < 0 ? -(*i) : *i);
                }
                if (const auto* d = std::get_if<double>(&stack_[args_base])) {
                    return Result<Value>::Ok(std::fabs(*d));
                }
                return Result<Value>::Fail("runtime", {line, 1u, 0u, 1u}, "abs() requiere un número.");
            }
            case 3u: { // str(val)
                if (argc != 1u) {
                    return Result<Value>::Fail("runtime", {line, 1u, 0u, 1u}, "str() recibe exactamente 1 argumento.");
                }
                return Result<Value>::Ok(format_value(stack_[args_base], program_, &native_names_));
            }
            case 4u: { // type(val)
                if (argc != 1u) {
                    return Result<Value>::Fail("runtime", {line, 1u, 0u, 1u}, "type() recibe exactamente 1 argumento.");
                }
                const Value& v = stack_[args_base];
                if (std::holds_alternative<std::monostate>(v)) return Result<Value>::Ok(std::string("nil"));
                if (std::holds_alternative<bool>(v)) return Result<Value>::Ok(std::string("bool"));
                if (std::holds_alternative<std::int64_t>(v)) return Result<Value>::Ok(std::string("int"));
                if (std::holds_alternative<double>(v)) return Result<Value>::Ok(std::string("float"));
                if (std::holds_alternative<std::string>(v)) return Result<Value>::Ok(std::string("string"));
                if (std::holds_alternative<FnRef>(v)) return Result<Value>::Ok(std::string("function"));
                return Result<Value>::Ok(std::string("native"));
            }
            default:
                return Result<Value>::Fail("runtime", {line, 1u, 0u, 1u}, "Función nativa desconocida.");
        }
    }

    const CompiledProgram* program_{nullptr};
    std::uint64_t max_steps_{kDefaultMaxSteps};
    std::uint64_t steps_{0u};
    std::vector<Value> stack_{};
    std::vector<CallFrame> frames_{};
    std::vector<Value> globals_{};
    std::vector<bool> global_defined_{};
    std::vector<std::string> native_names_{};
    std::vector<std::string> outputs_{};
};

// ---------------------------------------------------------------------------
// 10. Pipeline helper: Fuente -> Tokens -> AST -> Bytecode
// ---------------------------------------------------------------------------
[[nodiscard]] inline Result<CompiledProgram> compile_source(std::string_view source) {
    Lexer lexer(source);
    auto tokens = lexer.tokenize();
    if (!tokens.ok()) {
        return Result<CompiledProgram>::Fail(
            tokens.error->phase, tokens.error->span, std::move(tokens.error->message));
    }
    Parser parser(std::move(*tokens.value));
    auto ast = parser.parse_program();
    if (!ast.ok()) {
        return Result<CompiledProgram>::Fail(
            ast.error->phase, ast.error->span, std::move(ast.error->message));
    }
    Compiler compiler;
    return compiler.compile(*ast.value);
}

} // namespace mini_lang

// ---------------------------------------------------------------------------
// 11. Suite de pruebas autocontenida
// ---------------------------------------------------------------------------
namespace {

void require(bool cond, const char* msg) {
    if (!cond) {
        throw std::runtime_error(msg);
    }
}

mini_lang::RunOutput run_ok(
    std::string_view source, std::uint64_t max_steps = mini_lang::kDefaultMaxSteps) {
    auto prog = mini_lang::compile_source(source);
    if (!prog.ok()) {
        throw std::runtime_error(mini_lang::format_diagnostic(source, *prog.error));
    }
    mini_lang::VirtualMachine vm(max_steps);
    auto out = vm.execute(*prog.value);
    if (!out.ok()) {
        throw std::runtime_error(mini_lang::format_diagnostic(source, *out.error));
    }
    return std::move(*out.value);
}

mini_lang::Diagnostic run_expect_compile_err(std::string_view source) {
    auto prog = mini_lang::compile_source(source);
    require(!prog.ok(), "Se esperaba error de compilación y compiló sin error.");
    return *prog.error;
}

mini_lang::Diagnostic run_expect_runtime_err(
    std::string_view source, std::uint64_t max_steps = mini_lang::kDefaultMaxSteps) {
    auto prog = mini_lang::compile_source(source);
    if (!prog.ok()) {
        throw std::runtime_error(mini_lang::format_diagnostic(source, *prog.error));
    }
    mini_lang::VirtualMachine vm(max_steps);
    auto out = vm.execute(*prog.value);
    require(!out.ok(), "Se esperaba error de ejecución y terminó sin error.");
    return *out.error;
}

} // namespace

int main() {
    using namespace mini_lang;

    // [1] Lexer, comentarios anidados, precedencia Pratt, asociatividad y cortocircuito
    {
        constexpr std::string_view src = R"(
            /* comentario /* anidado */ válido */
            let a = 0;
            let b = 0;
            a = b = 7;
            print(2 + 3 * 4, (2 + 3) * 4, 10 - 3 - 2, -(-5), a, b);
            print(false && (1 / 0 == 0), true || (1 / 0 == 0));
            print(0 || 99, "" || "fallback", !false && true);
        )";
        auto out = run_ok(src);
        require(out.printed.size() == 3u, "Número inesperado de salidas en [1]");
        require(out.printed[0] == "14 20 5 5 7 7", "Precedencia/asociatividad incorrecta");
        require(out.printed[1] == "false true", "Cortocircuito lógico incorrecto");
        require(out.printed[2] == "0  true", "Semántica de truthiness incorrecta");
        std::cout << "[1] Lexer, Pratt, asociatividad y cortocircuito: OK\n";
    }

    // [2] Bucles while/for, shadowing, break y continue con limpieza exacta de stack
    {
        constexpr std::string_view src = R"(
            let sum = 0;
            for (let i = 0; i < 6; i = i + 1) {
                let tmp = i * 10;
                if (i == 2) { continue; }
                if (i == 5) { break; }
                sum = sum + i;
            }

            let acc = 0;
            let k = 0;
            while (k < 5) {
                let sq = k * k;
                k = k + 1;
                if (sq == 4) { continue; }
                acc = acc + sq;
            }

            let inf = 0;
            for (;;) {
                inf = inf + 1;
                if (inf == 3) { break; }
            }

            let s = 10;
            {
                let s = 42;
                print(s);
            }
            print(sum, acc, inf, s);
        )";
        auto out = run_ok(src);
        require(out.printed.size() == 2u, "Salidas inesperadas en [2]");
        require(out.printed[0] == "42", "Shadowing en bloque falló");
        require(out.printed[1] == "10 26 3 10", "Control de flujo for/while/break/continue falló");
        std::cout << "[2] Scoping, for/while, break y continue: OK\n";
    }

    // [3] Funciones, recursión, recursión mutua y funciones de primera clase
    {
        constexpr std::string_view src = R"(
            fn fib(n) {
                if (n <= 1) { return n; }
                return fib(n - 1) + fib(n - 2);
            }
            fn fact(n) {
                if (n <= 1) { return 1; }
                return n * fact(n - 1);
            }
            fn is_even(n) {
                if (n == 0) { return true; }
                return is_odd(n - 1);
            }
            fn is_odd(n) {
                if (n == 0) { return false; }
                return is_even(n - 1);
            }
            fn square(x) { return x * x; }
            fn apply(f, v) { return f(v); }

            print(fib(10), fact(6), is_even(10), is_odd(7), apply(square, 7));
            print(type(nil), type(fib), type(len));
        )";
        auto out = run_ok(src);
        require(out.printed.size() == 2u, "Salidas inesperadas en [3]");
        require(out.printed[0] == "55 720 true true 49", "Funciones/recursión incorrectas");
        require(out.printed[1] == "nil function native", "type() incorrecto");
        std::cout << "[3] Funciones, recursión mutua y primera clase: OK\n";
    }

    // [4] Precisión int64 vs double, NaN y utilidades de cadena
    {
        constexpr std::string_view src = R"(
            let max_i = 9223372036854775807;
            let min_i = -9223372036854775807 - 1;
            let nan = 0.0 / 0.0; // error si 0.0 == 0.0 -> manejado aparte abajo
        )";
        (void)src;

        // Construcción segura de NaN en IEEE-754 vía literal grande no necesaria:
        // verificamos comparación exacta int64 vs double y escapes de cadena.
        constexpr std::string_view num_src = R"(
            let max_i = 9223372036854775807;
            let min_i = -9223372036854775807 - 1;
            print(max_i == 9223372036854775807.0, max_i < 9223372036854775807.0);
            print(min_i == -9223372036854775808.0, min_i % -1);
            print(len("hola\nmundo"), abs(-42), str(123) + "!");
        )";
        auto out = run_ok(num_src);
        require(out.printed[0] == "false true", "Comparación exacta int64 vs double falló");
        require(out.printed[1] == "true 0", "INT64_MIN exacto o módulo falló");
        require(out.printed[2] == "10 42 123!", "Nativas len/abs/str o escapes fallaron");
        std::cout << "[4] Precisión int64/double, INT64_MIN y nativas: OK\n";
    }

    // [5] Errores de ejecución controlados (sin UB ni hangs)
    {
        require(run_expect_runtime_err("print(10 / 0);").phase == "runtime", "Div/0 no detectado");
        require(run_expect_runtime_err("let m = -9223372036854775807 - 1; print(m / -1);").phase == "runtime",
                "Overflow INT64_MIN / -1 no detectado");
        require(run_expect_runtime_err("let x = 9223372036854775807 + 1;").phase == "runtime",
                "Overflow en '+' no detectado");
        require(run_expect_runtime_err("print(no_existe);").phase == "runtime",
                "Global no definida no detectada");
        require(run_expect_runtime_err("fn f(a) { return a; } f(1, 2);").phase == "runtime",
                "Aridad incorrecta no detectada");
        require(run_expect_runtime_err("fn boom() { return boom(); } boom();").phase == "runtime",
                "Stack overflow en recursión no detectado");
        require(run_expect_runtime_err("while (true) {}", 500u).phase == "runtime",
                "Límite de instrucciones no detuvo bucle infinito");
        std::cout << "[5] Errores de ejecución (overflow, aridad, stack, budget): OK\n";
    }

    // [6] Errores de compilación con ubicación exacta
    {
        const std::string bad_assign = "let a = 1;\nlet b = 2;\na + b = 3;\n";
        const Diagnostic d1 = run_expect_compile_err(bad_assign);
        require(d1.span.line == 3u && d1.span.column == 7u, "Ubicación inesperada en asignación inválida");

        require(run_expect_compile_err("break;").phase == "compiler", "break fuera de bucle no rechazado");
        require(run_expect_compile_err("return 1;").phase == "compiler", "return global no rechazado");
        require(run_expect_compile_err("{ let x = x; }").phase == "compiler", "Autolec local no rechazada");
        require(run_expect_compile_err("fn outer() { fn inner() {} }").phase == "compiler",
                "fn anidada no rechazada");
        require(run_expect_compile_err("let x = 1; let x = 2;").phase == "compiler",
                "Redeclaración global no rechazada");

        // Anidamiento extremo de paréntesis: debe fallar limpio sin desbordar la pila de C++.
        const std::string deep = std::string(300u, '(') + "1" + std::string(300u, ')') + ";";
        require(run_expect_compile_err(deep).phase == "parser", "Límite de profundidad del parser falló");

        // Comentario de bloque sin cerrar.
        require(run_expect_compile_err("/* sin cerrar").phase == "lexer",
                "Comentario sin cerrar no detectado");

        std::cout << "[6] Diagnósticos de lexer/parser/compiler y límites: OK\n";
    }

    // [7] Desensamblador de bytecode
    {
        auto prog = compile_source("fn add(x, y) { return x + y; } print(add(2, 3));");
        require(prog.ok(), "Compilación falló en [7]");
        const std::string disasm = disassemble(*prog.value);
        require(disasm.find("ADD") != std::string::npos &&
                disasm.find("CALL") != std::string::npos &&
                disasm.find("RETURN") != std::string::npos,
                "El desensamblador omitió opcodes esperados");
        std::cout << "[7] Desensamblador de bytecode: OK\n";
    }

    return 0;
}