// src/lexer.cpp
#include "lexer.hpp"

#include <cerrno>
#include <cstdlib>
#include <unordered_map>

const char* tokenName(TokenKind kind) {
    // same order as TokenKind
    static const char* names[] = {
        "IDENT", "INT_LIT", "FLOAT_LIT", "CHAR_LIT", "STR_LIT",
        "TASK", "RETURN", "IF", "ELIF", "ELSE", "WHILE", "FOR", "IN",
        "BREAK", "CONTINUE", "SAY", "AND", "OR", "NOT",
        "TRUE", "FALSE", "TYPE", "VOID",
        "SWITCH", "CASE", "DEFAULT",
        "+", "-", "*", "/", "%",
        "=", "+=", "-=", "*=", "/=", "%=",
        "==", "!=", "<", ">", "<=", ">=",
        "->", "!", "(", ")", ",",
        "NEWLINE", "INDENT", "DEDENT", "EOF"};
    return names[static_cast<int>(kind)];
}

namespace {

const std::unordered_map<std::string, TokenKind> KEYWORDS = {
    {"TASK", TokenKind::KwTask},     {"RETURN", TokenKind::KwReturn},
    {"IF", TokenKind::KwIf},         {"ELIF", TokenKind::KwElif},
    {"ELSE", TokenKind::KwElse},     {"WHILE", TokenKind::KwWhile},
    {"FOR", TokenKind::KwFor},
    {"IN", TokenKind::KwIn},         {"BREAK", TokenKind::KwBreak},
    {"CONTINUE", TokenKind::KwContinue},
    {"SAY", TokenKind::KwSay},       {"VOID", TokenKind::KwVoid},
    {"SWITCH", TokenKind::KwSwitch}, {"CASE", TokenKind::KwCase},
    {"DEFAULT", TokenKind::KwDefault},
    {"AND", TokenKind::KwAnd},       {"OR", TokenKind::KwOr},
    {"NOT", TokenKind::KwNot},       {"TRUE", TokenKind::KwTrue},
    {"FALSE", TokenKind::KwFalse},
    {"INT", TokenKind::TypeName},    {"INT8", TokenKind::TypeName},
    {"INT16", TokenKind::TypeName},  {"INT32", TokenKind::TypeName},
    {"INT64", TokenKind::TypeName},  {"UINT8", TokenKind::TypeName},
    {"UINT16", TokenKind::TypeName}, {"UINT32", TokenKind::TypeName},
    {"UINT64", TokenKind::TypeName}, {"FLOAT", TokenKind::TypeName},
    {"FLOAT32", TokenKind::TypeName}, {"FLOAT64", TokenKind::TypeName},
    {"BOOL", TokenKind::TypeName},   {"STR", TokenKind::TypeName},
    {"CHAR", TokenKind::TypeName}};

// longer operators must come first
const std::pair<const char*, TokenKind> OPERATORS[] = {
    {"+=", TokenKind::PlusAssign},    {"-=", TokenKind::MinusAssign},
    {"*=", TokenKind::StarAssign},    {"/=", TokenKind::SlashAssign},
    {"%=", TokenKind::PercentAssign}, {"==", TokenKind::Equal},
    {"!=", TokenKind::NotEqual},      {"<=", TokenKind::LessEqual},
    {">=", TokenKind::GreaterEqual},  {"->", TokenKind::Arrow},
    {"+", TokenKind::Plus},           {"-", TokenKind::Minus},
    {"*", TokenKind::Star},           {"/", TokenKind::Slash},
    {"%", TokenKind::Percent},        {"=", TokenKind::Assign},
    {"<", TokenKind::Less},           {">", TokenKind::Greater},
    {"(", TokenKind::LParen},         {")", TokenKind::RParen},
    {",", TokenKind::Comma},          {"!", TokenKind::Bang}};

bool isDigit(char c) { return c >= '0' && c <= '9'; }
bool isNameStart(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}
bool isNameChar(char c) { return isNameStart(c) || isDigit(c); }

class Lexer {
public:
    explicit Lexer(const std::string& source) : src(source) {}

    std::vector<Token> run() {
        if (src.compare(0, 3, "\xEF\xBB\xBF") == 0) pos = 3;  // UTF-8 BOM

        while (pos < src.size()) {
            if (parens == 0 && !startLine()) continue;
            lexLine();
        }

        if (parens > 0) fail("missing ')'");
        while (depth > 0) {
            add(TokenKind::Dedent);
            --depth;
        }
        add(TokenKind::EndOfFile);
        return tokens;
    }

private:
    const std::string& src;
    std::vector<Token> tokens;
    size_t pos = 0;
    int line = 1;
    int depth = 0;
    int parens = 0;
    char indentChar = 0;  // ' ' or '\t', decided by the first indented line

    [[noreturn]] void fail(const std::string& message) const {
        throw CompileError(line, message);
    }

    void add(TokenKind kind, const std::string& text = "") {
        tokens.push_back({kind, text, line});
    }

    char peek(size_t offset = 0) const {
        return pos + offset < src.size() ? src[pos + offset] : '\0';
    }

    bool atLineEnd() const {
        return pos >= src.size() || peek() == '\n' || peek() == '\r' ||
               (peek() == '/' && peek(1) == '/');
    }

    void skipToNextLine() {
        while (pos < src.size() && src[pos] != '\n') ++pos;
        if (pos < src.size()) {
            ++pos;
            ++line;
        }
    }

    // Handles indentation. Returns false for blank and comment-only lines.
    bool startLine() {
        const size_t start = pos;
        while (peek() == ' ' || peek() == '\t') ++pos;
        const std::string indent = src.substr(start, pos - start);

        if (atLineEnd()) {
            skipToNextLine();
            return false;
        }

        int level = 0;
        if (!indent.empty()) {
            if (indent.find_first_not_of(indent[0]) != std::string::npos)
                fail("TAB and spaces are mixed in one line");
            if (indentChar == 0) indentChar = indent[0];
            if (indent[0] != indentChar)
                fail("this file mixes TAB and space indentation");

            if (indentChar == ' ') {
                if (indent.size() % 2 != 0)
                    fail("indentation must be a multiple of 2 spaces");
                level = static_cast<int>(indent.size() / 2);
            } else {
                level = static_cast<int>(indent.size());
            }
        }

        if (level > depth + 1) fail("indented more than one level");
        if (level > depth) {
            add(TokenKind::Indent);
            ++depth;
        }
        while (level < depth) {
            add(TokenKind::Dedent);
            --depth;
        }
        return true;
    }

    void lexLine() {
        while (!atLineEnd()) {
            const char c = peek();
            if (c == ' ' || c == '\t') {
                ++pos;
            } else if (isDigit(c)) {
                lexNumber();
            } else if (isNameStart(c)) {
                lexName();
            } else if (c == '"' || c == '\'') {
                lexString(c);
            } else {
                lexOperator();
            }
        }
        // inside parentheses a statement continues on the next line
        if (parens == 0) add(TokenKind::Newline);
        skipToNextLine();
    }

    void lexNumber() {
        const size_t start = pos;
        bool isFloat = false;
        while (isDigit(peek())) ++pos;
        if (peek() == '.' && isDigit(peek(1))) {
            isFloat = true;
            ++pos;
            while (isDigit(peek())) ++pos;
        }
        const std::string text = src.substr(start, pos - start);
        if (isNameChar(peek()) || peek() == '.')
            fail("invalid number '" + text + peek() + "'");

        if (!isFloat) {
            errno = 0;
            std::strtoull(text.c_str(), nullptr, 10);
            if (errno == ERANGE) fail("number too large: " + text);
        }
        add(isFloat ? TokenKind::FloatLiteral : TokenKind::IntLiteral, text);
    }

    void lexName() {
        const size_t start = pos;
        while (isNameChar(peek())) ++pos;
        const std::string text = src.substr(start, pos - start);
        const auto keyword = KEYWORDS.find(text);
        add(keyword != KEYWORDS.end() ? keyword->second : TokenKind::Identifier,
            text);
    }

    void lexString(char quote) {
        ++pos;
        std::string value;
        while (true) {
            if (pos >= src.size() || peek() == '\n' || peek() == '\r')
                fail("string is not closed");
            char c = src[pos++];
            if (c == quote) break;
            if (c == '\\') {
                const char e = peek();
                ++pos;
                if (e == 'n') c = '\n';
                else if (e == 't') c = '\t';
                else if (e == '\\' || e == '"' || e == '\'') c = e;
                else fail("unknown escape in string");
            }
            value += c;
        }
        if (quote == '"') {
            add(TokenKind::StringLiteral, value);
            return;
        }
        // '...' is exactly one ASCII character
        if (value.size() != 1 || static_cast<unsigned char>(value[0]) > 127)
            fail("'...' holds one ASCII CHAR, use \"...\" for text");
        add(TokenKind::CharLiteral, value);
    }

    void lexOperator() {
        for (const auto& op : OPERATORS) {
            const std::string text = op.first;
            if (src.compare(pos, text.size(), text) != 0) continue;
            if (op.second == TokenKind::LParen) ++parens;
            if (op.second == TokenKind::RParen && --parens < 0)
                fail("unexpected ')'");
            pos += text.size();
            add(op.second, text);
            return;
        }
        fail(std::string("unknown character '") + peek() + "'");
    }
};

}  // namespace

std::vector<Token> lex(const std::string& source) { return Lexer(source).run(); }