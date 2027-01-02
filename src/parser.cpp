// src/parser.cpp  -  recursive descent parser
#include "parser.hpp"

#include <cstdint>
#include <set>
#include <unordered_map>

#include "lexer.hpp"

namespace {

ExprPtr makeExpr(Expr::Kind kind, const std::string& text, int line) {
    auto e = std::make_unique<Expr>();
    e->kind = kind;
    e->text = text;
    e->line = line;
    return e;
}

bool isTypeToken(TokenKind k) { return k == TokenKind::TypeName; }

using Enums = std::unordered_map<std::string, std::shared_ptr<const EnumInfo>>;

// what each NAMESPACE declares
using Spaces = std::unordered_map<std::string, std::set<std::string>>;

class Parser {
public:
    Parser(const std::vector<Token>& tokens_, const Enums& enums_, const Spaces& spaces_,
           std::string space_ = "")
        : tokens(tokens_), enums(enums_), spaces(spaces_), space(std::move(space_)) {}

    Program program() {
        Program result;
        while (check(TokenKind::KwLoad)) {
            const std::string name = cur().text;
            if (name != "math" && name != "random" && name != "system" &&
                name != "regex" && name != "time")
                fail("unknown module <" + name + ">, there are <math>, <random>, "
                     "<system>, <regex>, and <time>");
            if (!result.loads.insert(name).second) fail("<" + name + "> is loaded twice");
            advance();
        }
        while (!check(TokenKind::EndOfFile)) {
            if (check(TokenKind::KwNamespace))
                namespaceBlock(result);
            else if (check(TokenKind::KwEnum))
                result.enums.push_back(skipEnum());
            else if (check(TokenKind::KwShared))
                result.statements.push_back(shared());
            else if (check(TokenKind::KwCue))
                result.tasks.push_back(task());
            else
                result.statements.push_back(statement());
        }
        return result;
    }

    // used for {...} inside SAYF
    ExprPtr wholeExpression() {
        ExprPtr e = expression();
        expect(TokenKind::EndOfFile, "end of expression");
        return e;
    }

private:
    const std::vector<Token>& tokens;
    const Enums& enums;
    const Spaces& spaces;
    std::string space;           // the NAMESPACE being read, or empty
    bool declaringMember = false;
    size_t pos = 0;

    // inside a NAMESPACE its own names need no prefix
    std::string qualify(const std::string& name) const {
        const auto it = spaces.find(space);
        return it != spaces.end() && it->second.count(name) ? space + "." + name : name;
    }

    // a parameter or local variable may not hide a name of its NAMESPACE
    void local(const std::string& name) const {
        if (qualify(name) != name)
            fail("'" + name + "' already belongs to NAMESPACE " + space);
    }

    // NAMESPACE name { CUEs, ENUMs, constants, and SHARED variables }
    void namespaceBlock(Program& result) {
        advance();  // NAMESPACE
        space = expect(TokenKind::Identifier, "a name after NAMESPACE").text;
        result.namespaces.insert(space);
        expect(TokenKind::LBrace, "'{'");
        while (!match(TokenKind::RBrace)) {
            if (check(TokenKind::KwEnum)) {
                result.enums.push_back(skipEnum());
            } else if (check(TokenKind::KwCue)) {
                result.tasks.push_back(task());
            } else {
                const int line = cur().line;
                declaringMember = true;
                StmtPtr s = check(TokenKind::KwShared) ? shared() : statement();
                declaringMember = false;
                if (s->kind != Stmt::Kind::VarDecl || !(s->constant || s->shared))
                    throw CompileError(line, "a NAMESPACE holds CUEs, ENUMs, constants, "
                                             "and SHARED variables");
                s->name = space + "." + s->name;
                result.statements.push_back(std::move(s));
            }
        }
        space.clear();
    }

    // the ENUM written at the current position, and how many tokens its name takes
    std::shared_ptr<const EnumInfo> enumHere(size_t& length) const {
        if (!check(TokenKind::Identifier)) return nullptr;
        length = 1;
        auto it = enums.find(qualify(cur().text));
        if (it == enums.end() && spaces.count(cur().text) && next().kind == TokenKind::Dot &&
            pos + 2 < tokens.size()) {
            length = 3;
            it = enums.find(cur().text + "." + tokens[pos + 2].text);
        }
        return it == enums.end() ? nullptr : it->second;
    }

    std::shared_ptr<const EnumInfo> takeEnum() {
        size_t length = 0;
        const auto info = enumHere(length);
        if (info)
            while (length--) advance();
        return info;
    }

    // Color c = ...   (but Color.RED is a value)
    bool atEnumDeclaration() const {
        size_t length = 0;
        if (!enumHere(length) || pos + length >= tokens.size()) return false;
        const TokenKind after = tokens[pos + length].kind;
        return after == TokenKind::Identifier || after == TokenKind::Bang ||
               after == TokenKind::Question;
    }

    // the names were collected before parsing, so only step over the definition
    std::shared_ptr<const EnumInfo> skipEnum() {
        advance();  // ENUM
        const auto info = enums.at(qualify(cur().text));
        while (!match(TokenKind::RBrace)) advance();
        return info;
    }

    // SHARED INT x = 0;
    StmtPtr shared() {
        advance();  // SHARED
        StmtPtr s = statement();
        if (s->kind != Stmt::Kind::VarDecl) fail("SHARED goes before a variable declaration");
        if (s->constant)
            throw CompileError(s->line, "CUEs can already read constants, remove SHARED or !");
        s->shared = true;
        return s;
    }


    const Token& cur() const { return tokens[pos]; }
    const Token& next() const {
        return tokens[pos + 1 < tokens.size() ? pos + 1 : pos];
    }
    bool check(TokenKind kind) const { return cur().kind == kind; }
    const Token& advance() {
        const Token& t = tokens[pos];
        if (pos + 1 < tokens.size()) ++pos;
        return t;
    }
    bool match(TokenKind kind) {
        if (!check(kind)) return false;
        advance();
        return true;
    }

    [[noreturn]] void fail(const std::string& message) const {
        throw CompileError(cur().line, message);
    }

    std::string found() const {
        return cur().text.empty() ? tokenName(cur().kind) : "'" + cur().text + "'";
    }

    const Token& expect(TokenKind kind, const std::string& what) {
        if (!check(kind)) fail("expected " + what + ", found " + found());
        return advance();
    }

    // INT, INT?, LIST(T), DICT(K, T), and any of them with ?
    Type type() {
        Type result;
        if (match(TokenKind::KwList)) {
            expect(TokenKind::LParen, "'(' after LIST");
            result = Type::listOf(type());
            expect(TokenKind::RParen, "')'");
        } else if (match(TokenKind::KwDict)) {
            expect(TokenKind::LParen, "'(' after DICT");
            const Type key = scalarType();
            if (key == Type::Float32 || key == Type::Float64)
                fail("a DICT key cannot be a floating point number");
            if (check(TokenKind::Question)) fail("a DICT key cannot be NULL");
            expect(TokenKind::Comma, "',' between key and value type");
            result = Type::dictOf(key, type());
            expect(TokenKind::RParen, "')'");
        } else {
            result = scalarType();
        }
        result.nullable = match(TokenKind::Question);
        return result;
    }

    // (T, T, ...): the values a CUE returns together
    Type tupleType() {
        advance();  // (
        std::vector<Type> parts;
        do parts.push_back(type());
        while (match(TokenKind::Comma));
        expect(TokenKind::RParen, "')'");
        if (parts.size() < 2) fail("write one result without ( ), as in -> INT");
        return Type::tupleOf(std::move(parts));
    }

    Type scalarType() {
        if (const auto info = takeEnum()) return Type::enumOf(info);
        if (!check(TokenKind::TypeName))
            fail("expected a type (INT, FLOAT, BOOL, STR, ...), found " + found());
        return typeFromName(advance().text);
    }

    Task task() {
        Task result;
        result.line = advance().line;  // CUE
        result.name = expect(TokenKind::Identifier, "CUE name").text;
        if (!space.empty()) result.name = space + "." + result.name;
        expect(TokenKind::LParen, "'('");
        if (!check(TokenKind::RParen)) {
            do {
                Param p;
                p.type = type();
                p.name = expect(TokenKind::Identifier, "parameter name").text;
                local(p.name);
                if (match(TokenKind::Assign))
                    p.value = expression();
                else if (!result.params.empty() && result.params.back().value)
                    fail("'" + p.name + "' needs a default, as the parameter before it has one");
                result.params.push_back(std::move(p));
            } while (match(TokenKind::Comma));
        }
        expect(TokenKind::RParen, "')'");
        if (match(TokenKind::Arrow) && !match(TokenKind::KwVoid))
            result.returnType = check(TokenKind::LParen) ? tupleType() : type();
        result.body = block();
        return result;
    }

    Block block() {
        expect(TokenKind::LBrace, "'{'");
        Block result;
        while (!match(TokenKind::RBrace)) {
            if (check(TokenKind::EndOfFile)) fail("missing '}'");
            result.push_back(statement());
        }
        return result;
    }

    StmtPtr make(Stmt::Kind kind, int line) {
        auto s = std::make_unique<Stmt>();
        s->kind = kind;
        s->line = line;
        return s;
    }

    // every simple statement ends with ;
    void endStatement() {
        if (match(TokenKind::Semicolon)) return;
        // report the line where the ; is missing, not the line after it
        throw CompileError(tokens[pos > 0 ? pos - 1 : 0].line, "missing ';'");
    }

    StmtPtr statement() {
        const int line = cur().line;
        switch (cur().kind) {
            case TokenKind::KwIf:
                return ifStatement();
            case TokenKind::KwWhile: {
                advance();
                auto s = make(Stmt::Kind::While, line);
                s->expr = condition("WHILE");
                if (check(TokenKind::Identifier) && cur().text == "DO")
                    fail("DO was removed, write only WHILE <condition>");
                s->body = block();
                return s;
            }
            case TokenKind::KwFor: {
                advance();
                auto s = make(Stmt::Kind::For, line);
                expect(TokenKind::LParen, "'(' after FOR");
                s->name = expect(TokenKind::Identifier, "loop variable").text;
                local(s->name);
                if (match(TokenKind::Comma)) {  // FOR (k, v IN dict)
                    s->valueName = expect(TokenKind::Identifier, "a name for the value").text;
                    local(s->valueName);
                }
                expect(TokenKind::KwIn, "IN");
                s->expr = expression();
                if (match(TokenKind::DotDot)) {  // start..end
                    s->start = std::move(s->expr);
                    s->expr = expression();
                    if (check(TokenKind::Identifier) && cur().text == "STEP") {
                        advance();
                        s->stride = expression();
                    }
                }
                if (match(TokenKind::KwIndex)) {
                    s->indexName = expect(TokenKind::Identifier, "index variable").text;
                    local(s->indexName);
                }
                expect(TokenKind::RParen, "')'");
                s->body = block();
                return s;
            }
            case TokenKind::KwReturn: {
                advance();
                auto s = make(Stmt::Kind::Return, line);
                if (!check(TokenKind::Semicolon)) {
                    s->expr = expression();
                    while (match(TokenKind::Comma)) s->values.push_back(expression());
                }
                endStatement();
                return s;
            }
            case TokenKind::KwBreak:
            case TokenKind::KwContinue: {
                auto s = make(check(TokenKind::KwBreak) ? Stmt::Kind::Break
                                                        : Stmt::Kind::Continue, line);
                advance();
                endStatement();
                return s;
            }
            case TokenKind::KwSay:
                return say("SAY");
            case TokenKind::KwSwitch:
                return switchStatement();
            case TokenKind::KwAttempt:
                return attemptStatement();
            case TokenKind::KwOtherwise:
                fail("OTHERWISE is only allowed after ATTEMPT { }");
            case TokenKind::KwCase:
            case TokenKind::KwDefault:
                fail(found() + " is only allowed inside SWITCH");
            case TokenKind::KwCue:
                fail("CUE is only allowed at the top level");
            case TokenKind::KwEnum:
                fail("ENUM is only allowed at the top level");
            case TokenKind::KwShared:
                fail("SHARED is only allowed at the top level");
            case TokenKind::KwNamespace:
                fail("NAMESPACE is only allowed at the top level");
            case TokenKind::KwLoad:
                fail("@LOAD is only allowed at the start of the file");
            default:
                break;
        }

        // PRINT and EPRINT are not reserved: a CUE of the same name wins
        if (check(TokenKind::Identifier) && (cur().text == "PRINT" || cur().text == "EPRINT") &&
            next().kind == TokenKind::LParen && !hasCue(cur().text))
            return say(cur().text);
        if (check(TokenKind::Identifier) && cur().text == "SAYF" &&
            next().kind == TokenKind::StringLiteral)
            fail("SAYF was removed, SAY(\"...{x}...\") does the same");
        if (check(TokenKind::Identifier) && cur().text == "TASK" &&
            next().kind == TokenKind::Identifier)
            fail("TASK was renamed to CUE");

        // INT x = 5, INT! x = 5, LIST(INT) x = []   (but INT(x) is a conversion)
        if (atEnumDeclaration() || check(TokenKind::KwList) || check(TokenKind::KwDict) ||
            (isTypeToken(cur().kind) && next().kind != TokenKind::LParen)) {
            auto s = make(Stmt::Kind::VarDecl, line);
            s->type = type();
            s->constant = match(TokenKind::Bang);
            s->name = expect(TokenKind::Identifier, "variable name").text;
            if (!declaringMember) local(s->name);
            declaringMember = false;
            if (check(TokenKind::Comma)) {  // INT a, STR b = f();
                s->kind = Stmt::Kind::Unpack;
                s->targets.push_back({s->type, s->name, s->constant});
                while (match(TokenKind::Comma)) {
                    Stmt::Target target;
                    target.type = type();
                    target.constant = match(TokenKind::Bang);
                    target.name = expect(TokenKind::Identifier, "variable name").text;
                    local(target.name);
                    s->targets.push_back(std::move(target));
                }
            }
            expect(TokenKind::Assign, "'=' (a variable needs a start value)");
            s->expr = expression();
            if (s->kind == Stmt::Kind::Unpack && check(TokenKind::Comma))
                fail("several values can only come from a CUE that returns them");
            endStatement();
            return s;
        }

        ExprPtr e = expression();
        const bool step = check(TokenKind::PlusPlus) || check(TokenKind::MinusMinus);
        if (step ||
            (cur().kind >= TokenKind::Assign && cur().kind <= TokenKind::ShiftRightAssign)) {
            auto s = make(Stmt::Kind::Assign, line);
            if (e->kind == Expr::Kind::Name) {
                s->name = e->text;
            } else if (e->kind == Expr::Kind::Index && rootOf(*e).kind == Expr::Kind::Name) {
                s->name = rootOf(*e).text;
                s->target = std::move(e);
            } else {
                fail("only a variable or a LIST/DICT item can be assigned");
            }
            if (step) {  // x++ is x += 1
                s->step = true;
                s->op = advance().text == "++" ? "+=" : "-=";
                s->expr = makeExpr(Expr::Kind::Int, "1", line);
            } else {
                s->op = advance().text;
                s->expr = expression();
            }
            endStatement();
            return s;
        }

        auto s = make(Stmt::Kind::Expression, line);
        if (e->kind != Expr::Kind::Call && e->kind != Expr::Kind::Method)
            throw CompileError(line, "this line does nothing");
        s->expr = std::move(e);
        endStatement();
        return s;
    }

    // the variable at the start of name[i][j]
    static const Expr& rootOf(const Expr& e) {
        return e.kind == Expr::Kind::Index ? rootOf(*e.args[0]) : e;
    }

    // IF (x), WHILE (x), SWITCH (x), CASE (x): the parentheses are required
    ExprPtr condition(const std::string& keyword) {
        expect(TokenKind::LParen, "'(' after " + keyword);
        ExprPtr e = expression();
        expect(TokenKind::RParen, "')'");
        return e;
    }

    // handles IF and ELIF
    StmtPtr ifStatement() {
        const std::string keyword = cur().text;
        auto s = make(Stmt::Kind::If, advance().line);
        s->expr = condition(keyword);
        s->body = block();
        if (check(TokenKind::KwElif))
            s->elseBody.push_back(ifStatement());
        else if (match(TokenKind::KwElse)) {
            if (check(TokenKind::KwIf))  // ELSE IF is the same as ELIF
                s->elseBody.push_back(ifStatement());
            else
                s->elseBody = block();
        }
        return s;
    }

    // ATTEMPT { } OTHERWISE (message, line) { }
    StmtPtr attemptStatement() {
        auto s = make(Stmt::Kind::Attempt, advance().line);
        s->body = block();
        expect(TokenKind::KwOtherwise, "OTHERWISE after ATTEMPT { }");
        expect(TokenKind::LParen, "'(' after OTHERWISE");
        s->name = expect(TokenKind::Identifier, "a name for the error message").text;
        expect(TokenKind::Comma, "',' then a name for the line number");
        s->indexName = expect(TokenKind::Identifier, "a name for the line number").text;
        local(s->name);
        local(s->indexName);
        expect(TokenKind::RParen, "')'");
        s->elseBody = block();
        return s;
    }

    StmtPtr switchStatement() {
        auto s = make(Stmt::Kind::Switch, advance().line);
        s->expr = condition("SWITCH");
        expect(TokenKind::LBrace, "'{'");
        while (check(TokenKind::KwCase)) {
            auto c = make(Stmt::Kind::Case, advance().line);
            expect(TokenKind::LParen, "'(' after CASE");
            c->expr = expression();
            while (match(TokenKind::Comma)) c->values.push_back(expression());
            expect(TokenKind::RParen, "')'");
            c->body = block();
            s->body.push_back(std::move(c));
        }
        if (s->body.empty()) fail("SWITCH needs at least one CASE");
        if (match(TokenKind::KwDefault)) s->elseBody = block();
        expect(TokenKind::RBrace, "CASE, DEFAULT, or '}'");
        return s;
    }

    bool hasCue(const std::string& name) const {
        for (size_t i = 0; i + 1 < tokens.size(); ++i)
            if (tokens[i].kind == TokenKind::KwCue && tokens[i + 1].text == name) return true;
        return false;
    }

    // SAY(a, b, ...)  prints the values separated by spaces; PRINT and EPRINT do too
    StmtPtr say(const std::string& command) {
        auto s = make(Stmt::Kind::Say, advance().line);
        s->op = command;
        expect(TokenKind::LParen, "'(' after " + command);
        do {
            if (!s->parts.empty())
                s->parts.push_back(makeExpr(Expr::Kind::Str, " ", s->line));
            s->parts.push_back(expression());
        } while (match(TokenKind::Comma));
        expect(TokenKind::RParen, "')'");
        endStatement();
        return s;
    }

    // every "..." may contain {expressions}; {{ and }} are plain braces
    ExprPtr text(const std::string& source, int line) {
        auto joined = makeExpr(Expr::Kind::Text, "text", line);
        std::string plain;
        bool inserted = false;
        const auto flush = [&] {
            if (!plain.empty())
                joined->args.push_back(makeExpr(Expr::Kind::Str, plain, line));
            plain.clear();
        };
        for (size_t i = 0; i < source.size(); ++i) {
            const char c = source[i];
            if ((c == '{' || c == '}') && i + 1 < source.size() && source[i + 1] == c) {
                plain += c;
                ++i;
            } else if (c == '}') {
                throw CompileError(line, "'}' without '{' in a STR, write '}}' for a brace");
            } else if (c == '{') {
                const size_t close = closingBrace(source, i);
                if (close == std::string::npos)
                    throw CompileError(line, "'{' is not closed in a STR, write '{{' for a brace");
                flush();
                joined->args.push_back(
                    interpolation(source.substr(i + 1, close - i - 1), line));
                inserted = true;
                i = close;
            } else {
                plain += c;
            }
        }
        if (!inserted) return makeExpr(Expr::Kind::Str, plain, line);
        flush();
        return joined;
    }

    // the '}' of the '{' at `open`: braces and quotes inside the value are skipped
    static size_t closingBrace(const std::string& source, size_t open) {
        int depth = 0;
        char quote = 0;
        bool raw = false;
        for (size_t i = open; i < source.size(); ++i) {
            const char c = source[i];
            if (quote) {
                if (c == '\\' && !raw) ++i;
                else if (c == quote) quote = 0;
            } else if (c == '"' || c == '\'') {
                quote = c;
                raw = c == '"' && i > 0 && source[i - 1] == 'r' &&
                      (i < 2 || !(std::isalnum(static_cast<unsigned char>(source[i - 2])) ||
                                  source[i - 2] == '_'));
            } else if (c == '{') {
                ++depth;
            } else if (c == '}' && --depth == 0) {
                return i;
            }
        }
        return std::string::npos;
    }

    ExprPtr interpolation(const std::string& code, int line) {
        const size_t first = code.find_first_not_of(" \t");
        if (first == std::string::npos)
            throw CompileError(line, "empty {} in a STR");
        try {
            std::vector<Token> inner = lex(code.substr(first));
            for (Token& t : inner) t.line = line;
            return Parser(inner, enums, spaces, space).wholeExpression();
        } catch (const CompileError& error) {
            throw CompileError(line, error.what());
        }
    }

    // ---------- expressions, lowest precedence first ----------
    ExprPtr binary(const Token& op, ExprPtr left, ExprPtr right) {
        auto e = makeExpr(Expr::Kind::Binary, op.text, op.line);
        e->args.push_back(std::move(left));
        e->args.push_back(std::move(right));
        return e;
    }

    ExprPtr unary(const Token& op, ExprPtr operand) {
        auto e = makeExpr(Expr::Kind::Unary, op.text, op.line);
        e->args.push_back(std::move(operand));
        return e;
    }

    ExprPtr expression() {
        ExprPtr left = andExpr();
        while (check(TokenKind::KwOr)) {
            const Token& op = advance();
            left = binary(op, std::move(left), andExpr());
        }
        return left;
    }

    ExprPtr andExpr() {
        ExprPtr left = notExpr();
        while (check(TokenKind::KwAnd)) {
            const Token& op = advance();
            left = binary(op, std::move(left), notExpr());
        }
        return left;
    }

    ExprPtr notExpr() {
        if (check(TokenKind::KwNot)) {
            const Token& op = advance();
            return unary(op, notExpr());
        }
        return comparison();
    }

    bool atComparison() const {
        return cur().kind >= TokenKind::Equal && cur().kind <= TokenKind::GreaterEqual;
    }

    // weakest first: |  ^  &  << >>  (all bind tighter than comparisons)
    ExprPtr bitOr() {
        ExprPtr left = bitXor();
        while (check(TokenKind::Pipe)) {
            const Token& op = advance();
            left = binary(op, std::move(left), bitXor());
        }
        return left;
    }

    ExprPtr bitXor() {
        ExprPtr left = bitAnd();
        while (check(TokenKind::Caret)) {
            const Token& op = advance();
            left = binary(op, std::move(left), bitAnd());
        }
        return left;
    }

    ExprPtr bitAnd() {
        ExprPtr left = shift();
        while (check(TokenKind::Amp)) {
            const Token& op = advance();
            left = binary(op, std::move(left), shift());
        }
        return left;
    }

    ExprPtr shift() {
        ExprPtr left = sum();
        while (check(TokenKind::ShiftLeft) || check(TokenKind::ShiftRight)) {
            const Token& op = advance();
            left = binary(op, std::move(left), sum());
        }
        return left;
    }

    // x IS INT, x IS NULL, x IS NOT NULL
    ExprPtr isTest(ExprPtr left) {
        const int line = advance().line;  // IS
        const bool negated = match(TokenKind::KwNot);
        if (check(TokenKind::KwNull)) {
            advance();
            auto test = makeExpr(Expr::Kind::Binary, negated ? "!=" : "==", line);
            test->args.push_back(std::move(left));
            test->args.push_back(makeExpr(Expr::Kind::Null, "NULL", line));
            return test;
        }
        auto test = makeExpr(Expr::Kind::Is, "IS", line);
        test->asked = type();
        test->args.push_back(std::move(left));
        if (!negated) return test;
        auto inverse = makeExpr(Expr::Kind::Unary, "NOT", line);
        inverse->args.push_back(std::move(test));
        return inverse;
    }

    // a ?? b: a, or b when a is NULL
    ExprPtr coalesce() {
        ExprPtr left = bitOr();
        if (check(TokenKind::QuestionQuestion)) {
            const Token& op = advance();
            return binary(op, std::move(left), coalesce());
        }
        return left;
    }

    ExprPtr comparison() {
        ExprPtr left = coalesce();
        if (check(TokenKind::KwIs)) return isTest(std::move(left));
        if (atComparison()) {
            const Token& op = advance();
            left = binary(op, std::move(left), coalesce());
            if (atComparison()) fail("comparisons cannot be chained, use AND");
        }
        return left;
    }

    ExprPtr sum() {
        ExprPtr left = term();
        while (check(TokenKind::Plus) || check(TokenKind::Minus)) {
            const Token& op = advance();
            left = binary(op, std::move(left), term());
        }
        return left;
    }

    ExprPtr term() {
        ExprPtr left = factor();
        while (check(TokenKind::Star) || check(TokenKind::Slash) ||
               check(TokenKind::Percent)) {
            const Token& op = advance();
            left = binary(op, std::move(left), factor());
        }
        return left;
    }

    ExprPtr factor() {
        if (check(TokenKind::Minus) || check(TokenKind::Tilde)) {
            const Token& op = advance();
            return unary(op, factor());
        }
        return power();
    }

    // ** binds tighter than a minus before it: -2 ** 2 is -4; 2 ** 3 ** 2 is 2 ** 9
    ExprPtr power() {
        ExprPtr base = postfix();
        if (check(TokenKind::StarStar)) {
            const Token& op = advance();
            return binary(op, std::move(base), factor());
        }
        return base;
    }

    // list[i] and list.METHOD(...)
    ExprPtr postfix() {
        ExprPtr e = primary();
        while (true) {
            const int line = cur().line;
            if (match(TokenKind::LBracket)) {
                auto item = makeExpr(Expr::Kind::Index, "[]", line);
                item->args.push_back(std::move(e));
                item->args.push_back(expression());
                if (match(TokenKind::DotDot)) {  // x[a..b] is x.SLICE(a, b)
                    item->kind = Expr::Kind::Method;
                    item->text = "SLICE";
                    item->args.push_back(expression());
                }
                expect(TokenKind::RBracket, "']'");
                e = std::move(item);
            } else if (match(TokenKind::Dot)) {
                const std::string name =
                    expect(TokenKind::Identifier, "a method name after '.'").text;
                auto method = makeExpr(Expr::Kind::Method, name, line);
                method->args.push_back(std::move(e));
                expect(TokenKind::LParen, "'('");
                arguments(*method, TokenKind::RParen, "')'");
                e = std::move(method);
            } else {
                return e;
            }
        }
    }

    // comma separated expressions up to the closing token
    void arguments(Expr& into, TokenKind close, const std::string& what) {
        if (!check(close)) {
            do {
                if (into.kind == Expr::Kind::List && !into.args.empty() && check(close))
                    break;  // [1, 2, ]
                if (into.kind == Expr::Kind::Call) {  // f(a: 1)
                    std::string name;
                    if (check(TokenKind::Identifier) && next().kind == TokenKind::Colon) {
                        name = advance().text;
                        advance();
                    }
                    into.names.push_back(name);
                }
                into.args.push_back(expression());
            } while (match(TokenKind::Comma));
        }
        expect(close, what);
    }

    ExprPtr primary() {
        const Token& t = cur();
        switch (t.kind) {
            case TokenKind::IntLiteral:
                advance();
                return makeExpr(Expr::Kind::Int, t.text, t.line);
            case TokenKind::FloatLiteral:
                advance();
                return makeExpr(Expr::Kind::Float, t.text, t.line);
            case TokenKind::CharLiteral:
                advance();
                return makeExpr(Expr::Kind::Char, t.text, t.line);
            case TokenKind::StringLiteral:
                advance();
                return text(t.text, t.line);
            case TokenKind::KwTrue:
            case TokenKind::KwFalse:
                advance();
                return makeExpr(Expr::Kind::Bool, t.text, t.line);
            case TokenKind::KwNull:
                advance();
                return makeExpr(Expr::Kind::Null, t.text, t.line);
            case TokenKind::LBracket: {
                advance();
                auto list = makeExpr(Expr::Kind::List, "list", t.line);
                arguments(*list, TokenKind::RBracket, "']'");
                return list;
            }
            case TokenKind::LBrace: {
                advance();
                auto dict = makeExpr(Expr::Kind::Dict, "dict", t.line);
                if (!check(TokenKind::RBrace)) {
                    do {
                        if (!dict->args.empty() && check(TokenKind::RBrace)) break;  // {1: 2, }
                        dict->args.push_back(expression());
                        expect(TokenKind::Colon, "':' between key and value");
                        dict->args.push_back(expression());
                    } while (match(TokenKind::Comma));
                }
                expect(TokenKind::RBrace, "'}'");
                return dict;
            }
            case TokenKind::LParen: {
                advance();
                ExprPtr e = expression();
                expect(TokenKind::RParen, "')'");
                return e;
            }
            default:
                break;
        }

        if (t.kind != TokenKind::Identifier && !isTypeToken(t.kind))
            fail("expected a value, found " + found());

        if (const auto info = takeEnum()) {  // Color.RED
            expect(TokenKind::Dot, "'.' and a value of " + info->name);
            const std::string member =
                expect(TokenKind::Identifier, "a value of " + info->name).text;
            for (size_t i = 0; i < info->members.size(); ++i)
                if (info->members[i] == member) {
                    auto value = makeExpr(Expr::Kind::Enum,
                                          std::to_string(info->values[i]), t.line);
                    value->type = Type::enumOf(info);
                    return value;
                }
            throw CompileError(t.line, "ENUM " + info->name + " has no value " + member);
        }

        advance();
        std::string name = qualify(t.text);
        if (spaces.count(t.text) && match(TokenKind::Dot)) {  // geo.area
            const std::string member =
                expect(TokenKind::Identifier, "a name in NAMESPACE " + t.text).text;
            if (!spaces.at(t.text).count(member))
                throw CompileError(t.line, "NAMESPACE " + t.text + " has no '" + member + "'");
            name = t.text + "." + member;
        }

        if (!check(TokenKind::LParen)) {
            if (isTypeToken(t.kind)) fail("expected '(' after " + t.text);
            return makeExpr(Expr::Kind::Name, name, t.line);
        }

        advance();  // (
        auto call = makeExpr(Expr::Kind::Call, name, t.line);
        arguments(*call, TokenKind::RParen, "')'");
        return call;
    }
};

// every ENUM and NAMESPACE member is known before parsing, so it can be used early
void collect(const std::vector<Token>& tokens, Enums& enums, Spaces& spaces) {
    size_t i = 0;
    const auto expect = [&](TokenKind kind, const char* what) -> const Token& {
        if (tokens[i].kind != kind)
            throw CompileError(tokens[i].line, std::string("expected ") + what);
        return tokens[i++];
    };
    std::string space;
    int braces = 0, parens = 0;  // inside the NAMESPACE
    while (tokens[i].kind != TokenKind::EndOfFile) {
        const TokenKind kind = tokens[i].kind;
        const bool member = !space.empty() && braces == 1 && parens == 0;
        if (kind == TokenKind::KwNamespace && space.empty()) {
            ++i;
            space = expect(TokenKind::Identifier, "a name after NAMESPACE").text;
            spaces[space];
            braces = parens = 0;
        } else if (kind == TokenKind::KwEnum) {
            auto info = std::make_shared<EnumInfo>();
            info->line = tokens[i++].line;
            info->name = expect(TokenKind::Identifier, "a name after ENUM").text;
            if (!space.empty()) {
                spaces[space].insert(info->name);
                info->name = space + "." + info->name;
            }
            expect(TokenKind::LBrace, "'{' after the ENUM name");
            long long next = 0;
            do {
                if (tokens[i].kind == TokenKind::RBrace && !info->members.empty()) break;
                const Token& name = expect(TokenKind::Identifier, "a name inside ENUM { }");
                if (tokens[i].kind == TokenKind::Assign) {  // RED = 5
                    ++i;
                    const bool negative = tokens[i].kind == TokenKind::Minus;
                    if (negative) ++i;
                    const Token& number =
                        expect(TokenKind::IntLiteral, "an integer after '='");
                    if (number.text.size() > 10)
                        throw CompileError(number.line, "the ENUM value is too large");
                    next = std::stoll(number.text) * (negative ? -1 : 1);
                }
                if (next > INT32_MAX || next < INT32_MIN)
                    throw CompileError(name.line, "the ENUM value is too large");
                for (size_t k = 0; k < info->members.size(); ++k) {
                    if (info->members[k] == name.text)
                        throw CompileError(name.line, name.text + " is listed twice");
                    if (info->values[k] == next)
                        throw CompileError(name.line, name.text + " and " + info->members[k] +
                                                          " have the same value");
                }
                info->members.push_back(name.text);
                info->values.push_back(next++);
            } while (tokens[i].kind == TokenKind::Comma && ++i);
            expect(TokenKind::RBrace, "',' or '}' in ENUM");
            if (!enums.emplace(info->name, info).second)
                throw CompileError(info->line, "ENUM " + info->name + " is defined twice");
        } else {
            if (!space.empty()) {
                if (member && kind == TokenKind::KwCue &&
                    tokens[i + 1].kind == TokenKind::Identifier)
                    spaces[space].insert(tokens[i + 1].text);
                if (member && kind == TokenKind::Identifier &&
                    tokens[i + 1].kind == TokenKind::Assign)
                    spaces[space].insert(tokens[i].text);
                if (kind == TokenKind::LParen) ++parens;
                if (kind == TokenKind::RParen) --parens;
                if (kind == TokenKind::LBrace) ++braces;
                if (kind == TokenKind::RBrace && --braces == 0) space.clear();
            }
            ++i;
        }
    }
}

}  // namespace

Program parse(const std::vector<Token>& tokens) {
    Enums enums;
    Spaces spaces;
    collect(tokens, enums, spaces);
    return Parser(tokens, enums, spaces).program();
}