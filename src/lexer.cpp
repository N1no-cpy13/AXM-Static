// src/lexer.cpp
#include "lexer.hpp"

#include <cerrno>
#include <cstdlib>
#include <unordered_map>

const char* tokenName(TokenKind kind) {
    // same order as TokenKind
    static const char* names[] = {
        "IDENT", "INT_LIT", "FLOAT_LIT", "CHAR_LIT", "STR_LIT",
        "CUE", "RETURN", "IF", "ELIF", "ELSE", "WHILE", "FOR", "IN",
        "BREAK", "CONTINUE", "SAY", "AND", "OR", "NOT",
        "TRUE", "FALSE", "TYPE", "VOID",
        "SWITCH", "CASE", "DEFAULT", "LIST", "NULL", "DICT", "INDEX", "ATTEMPT", "OTHERWISE", "ENUM", "@LOAD", "SHARED", "NAMESPACE", "IS",
        "+", "-", "*", "/", "%",
        "&", "|", "^", "~", "<<", ">>",
        "=", "+=", "-=", "*=", "/=", "%=",
        "&=", "|=", "^=", "<<=", ">>=",
        "==", "!=", "<", ">", "<=", ">=",
        "->", "!", "(", ")", "{", "}", ",", ";", "[", "]", ".", "?", ":",
        "++", "--", "..",
        "end of file"};
    return names[static_cast<int>(kind)];
}

namespace {

const std::unordered_map<std::string, TokenKind> KEYWORDS = {
    {"CUE", TokenKind::KwCue},       {"RETURN", TokenKind::KwReturn},
    {"IF", TokenKind::KwIf},         {"ELIF", TokenKind::KwElif},
    {"ELSE", TokenKind::KwElse},     {"WHILE", TokenKind::KwWhile},
    {"FOR", TokenKind::KwFor},
    {"IN", TokenKind::KwIn},         {"BREAK", TokenKind::KwBreak},
    {"CONTINUE", TokenKind::KwContinue},
    {"SAY", TokenKind::KwSay},       {"VOID", TokenKind::KwVoid},
    {"SWITCH", TokenKind::KwSwitch}, {"CASE", TokenKind::KwCase},
    {"DEFAULT", TokenKind::KwDefault},
    {"LIST", TokenKind::KwList},     {"NULL", TokenKind::KwNull},
    {"DICT", TokenKind::KwDict},     {"ENUM", TokenKind::KwEnum},
    {"SHARED", TokenKind::KwShared},
    {"NAMESPACE", TokenKind::KwNamespace}, {"IS", TokenKind::KwIs},
    {"INDEX", TokenKind::KwIndex},
    {"ATTEMPT", TokenKind::KwAttempt}, {"OTHERWISE", TokenKind::KwOtherwise},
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
    {"<<=", TokenKind::ShiftLeftAssign}, {">>=", TokenKind::ShiftRightAssign},
    {"<<", TokenKind::ShiftLeft},     {">>", TokenKind::ShiftRight},
    {"&=", TokenKind::AmpAssign},     {"|=", TokenKind::PipeAssign},
    {"^=", TokenKind::CaretAssign},   {"&", TokenKind::Amp},
    {"|", TokenKind::Pipe},           {"^", TokenKind::Caret},
    {"~", TokenKind::Tilde},
    {"++", TokenKind::PlusPlus},      {"--", TokenKind::MinusMinus},
    {"..", TokenKind::DotDot},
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
    {",", TokenKind::Comma},          {"!", TokenKind::Bang},
    {"{", TokenKind::LBrace},         {"}", TokenKind::RBrace},
    {";", TokenKind::Semicolon},
    {"[", TokenKind::LBracket},       {"]", TokenKind::RBracket},
    {".", TokenKind::Dot},            {"?", TokenKind::Question},
    {":", TokenKind::Colon}};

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

        // line breaks and indentation are only spacing: ; and { } give the structure
        while (pos < src.size()) {
            const char c = peek();
            if (c == '\n') {
                ++pos;
                ++line;
            } else if (c == ' ' || c == '\t' || c == '\r') {
                ++pos;
            } else if (c == '/' && peek(1) == '/') {
                while (pos < src.size() && peek() != '\n') ++pos;
            } else if (c == '/' && peek(1) == '*') {
                blockComment();
            } else if (c == '@') {
                lexLoad();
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
        add(TokenKind::EndOfFile);
        return tokens;
    }

private:
    const std::string& src;
    std::vector<Token> tokens;
    size_t pos = 0;
    int line = 1;

    [[noreturn]] void fail(const std::string& message) const {
        throw CompileError(line, message);
    }

    void add(TokenKind kind, const std::string& text = "") {
        tokens.push_back({kind, text, line});
    }

    char peek(size_t offset = 0) const {
        return pos + offset < src.size() ? src[pos + offset] : '\0';
    }

    // /* ... */ over any number of lines, not nested
    void blockComment() {
        const size_t close = src.find("*/", pos + 2);
        if (close == std::string::npos) fail("comment is not closed, add */");
        for (; pos < close + 2; ++pos)
            if (src[pos] == '\n') ++line;
    }

    // @LOAD <name>, alone on its line
    void lexLoad() {
        const char* usage = "write it as @LOAD <name>, such as @LOAD <math>";
        if (src.compare(pos, 5, "@LOAD") != 0 || isNameChar(peek(5))) fail(usage);
        pos += 5;
        const auto blanks = [&] {
            while (peek() == ' ' || peek() == '\t' || peek() == '\r') ++pos;
        };
        blanks();
        if (peek() != '<') fail(usage);
        ++pos;
        const size_t start = pos;
        while (isNameChar(peek())) ++pos;
        const std::string name = src.substr(start, pos - start);
        if (name.empty() || peek() != '>') fail(usage);
        ++pos;
        blanks();
        if (peek() == ';') fail("@LOAD takes no ';'");
        if (pos < src.size() && peek() != '\n' && !(peek() == '/' && (peek(1) == '/' || peek(1) == '*')))
            fail("@LOAD must be alone on its line");
        add(TokenKind::KwLoad, name);
    }

    // 0xFF and 0b1010, kept as decimal text for the later stages
    void lexBased(int base) {
        pos += 2;
        const size_t start = pos;
        while (isNameChar(peek())) ++pos;
        const std::string digits = src.substr(start, pos - start);
        const char* allowed = base == 16 ? "0123456789abcdefABCDEF" : "01";
        if (digits.empty() || digits.find_first_not_of(allowed) != std::string::npos ||
            peek() == '.')
            fail(std::string("invalid ") + (base == 16 ? "hex" : "binary") + " number");
        errno = 0;
        const unsigned long long number = std::strtoull(digits.c_str(), nullptr, base);
        if (errno == ERANGE) fail("number too large: " + digits);
        add(TokenKind::IntLiteral, std::to_string(number));
    }

    void lexNumber() {
        if (peek() == '0' && (peek(1) == 'x' || peek(1) == 'X')) return lexBased(16);
        if (peek() == '0' && (peek(1) == 'b' || peek(1) == 'B')) return lexBased(2);
        const size_t start = pos;
        bool isFloat = false;
        while (isDigit(peek())) ++pos;
        if (peek() == '.' && isDigit(peek(1))) {
            isFloat = true;
            ++pos;
            while (isDigit(peek())) ++pos;
        }
        const std::string text = src.substr(start, pos - start);
        if (isNameChar(peek()) || (peek() == '.' && peek(1) != '.'))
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
                else if (e == 'r') c = '\r';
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
            pos += text.size();
            add(op.second, text);
            return;
        }
        fail(std::string("unknown character '") + peek() + "'");
    }
};

}  // namespace

std::vector<Token> lex(const std::string& source) { return Lexer(source).run(); }