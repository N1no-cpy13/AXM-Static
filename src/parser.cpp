// src/parser.cpp  -  recursive descent parser
#include "parser.hpp"

#include "lexer.hpp"

namespace {

ExprPtr makeExpr(Expr::Kind kind, const std::string& text, int line) {
    auto e = std::make_unique<Expr>();
    e->kind = kind;
    e->text = text;
    e->line = line;
    return e;
}

bool isTypeToken(TokenKind k) {
    return k == TokenKind::KwInt || k == TokenKind::KwFloat ||
           k == TokenKind::KwBool || k == TokenKind::KwStr;
}

class Parser {
public:
    explicit Parser(const std::vector<Token>& tokens_) : tokens(tokens_) {}

    Program program() {
        Program result;
        while (!check(TokenKind::EndOfFile)) {
            if (check(TokenKind::KwTask))
                result.tasks.push_back(task());
            else
                result.statements.push_back(statement());
        }
        return result;
    }

    // used for {...} inside SAYF
    ExprPtr wholeExpression() {
        ExprPtr e = expression();
        expect(TokenKind::Newline, "end of expression");
        expect(TokenKind::EndOfFile, "end of expression");
        return e;
    }

private:
    const std::vector<Token>& tokens;
    size_t pos = 0;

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

    Type type() {
        switch (cur().kind) {
            case TokenKind::KwInt: advance(); return Type::Int;
            case TokenKind::KwFloat: advance(); return Type::Float;
            case TokenKind::KwBool: advance(); return Type::Bool;
            case TokenKind::KwStr: advance(); return Type::Str;
            default: fail("expected a type (INT, FLOAT, BOOL, STR), found " + found());
        }
    }

    Task task() {
        Task result;
        result.line = advance().line;  // TASK
        result.name = expect(TokenKind::Identifier, "task name").text;
        expect(TokenKind::LParen, "'('");
        if (!check(TokenKind::RParen)) {
            do {
                Param p;
                p.type = type();
                p.name = expect(TokenKind::Identifier, "parameter name").text;
                result.params.push_back(p);
            } while (match(TokenKind::Comma));
        }
        expect(TokenKind::RParen, "')'");
        if (match(TokenKind::Arrow)) result.returnType = type();
        result.body = block();
        return result;
    }

    Block block() {
        expect(TokenKind::Newline, "end of line");
        expect(TokenKind::Indent, "an indented block");
        Block result;
        while (!match(TokenKind::Dedent)) result.push_back(statement());
        return result;
    }

    StmtPtr make(Stmt::Kind kind, int line) {
        auto s = std::make_unique<Stmt>();
        s->kind = kind;
        s->line = line;
        return s;
    }

    void endLine() { expect(TokenKind::Newline, "end of line"); }

    StmtPtr statement() {
        const int line = cur().line;
        switch (cur().kind) {
            case TokenKind::KwIf:
                return ifStatement();
            case TokenKind::KwWhile: {
                advance();
                auto s = make(Stmt::Kind::While, line);
                s->expr = expression();
                expect(TokenKind::KwDo, "DO");
                s->body = block();
                return s;
            }
            case TokenKind::KwFor: {
                advance();
                auto s = make(Stmt::Kind::For, line);
                s->name = expect(TokenKind::Identifier, "loop variable").text;
                expect(TokenKind::KwIn, "IN");
                s->expr = expression();
                s->body = block();
                return s;
            }
            case TokenKind::KwReturn: {
                advance();
                auto s = make(Stmt::Kind::Return, line);
                if (!check(TokenKind::Newline)) s->expr = expression();
                endLine();
                return s;
            }
            case TokenKind::KwBreak:
            case TokenKind::KwContinue: {
                auto s = make(check(TokenKind::KwBreak) ? Stmt::Kind::Break
                                                        : Stmt::Kind::Continue, line);
                advance();
                endLine();
                return s;
            }
            case TokenKind::KwSay: {
                advance();
                auto s = make(Stmt::Kind::Say, line);
                s->expr = expression();
                endLine();
                return s;
            }
            case TokenKind::KwSayf:
                return sayf();
            case TokenKind::KwTask:
                fail("TASK is only allowed at the top level");
            default:
                break;
        }

        // INT x = 5   (but INT(x) is a conversion)
        if (isTypeToken(cur().kind) && next().kind != TokenKind::LParen) {
            auto s = make(Stmt::Kind::VarDecl, line);
            s->type = type();
            s->name = expect(TokenKind::Identifier, "variable name").text;
            expect(TokenKind::Assign, "'=' (a variable needs a start value)");
            s->expr = expression();
            endLine();
            return s;
        }

        const TokenKind k = next().kind;
        if (check(TokenKind::Identifier) && k >= TokenKind::Assign &&
            k <= TokenKind::PercentAssign) {
            auto s = make(Stmt::Kind::Assign, line);
            s->name = advance().text;
            s->op = advance().text;
            s->expr = expression();
            endLine();
            return s;
        }

        auto s = make(Stmt::Kind::Expression, line);
        s->expr = expression();
        if (s->expr->kind != Expr::Kind::Call)
            throw CompileError(line, "this line does nothing");
        endLine();
        return s;
    }

    // handles IF and ELIF
    StmtPtr ifStatement() {
        auto s = make(Stmt::Kind::If, advance().line);
        s->expr = expression();
        s->body = block();
        if (check(TokenKind::KwElif)) {
            s->elseBody.push_back(ifStatement());
        } else if (match(TokenKind::KwElse)) {
            s->elseBody = block();
        }
        return s;
    }

    StmtPtr sayf() {
        auto s = make(Stmt::Kind::Sayf, advance().line);
        const std::string text =
            expect(TokenKind::StringLiteral, "a string after SAYF").text;
        size_t start = 0;
        while (start < text.size()) {
            const size_t open = text.find('{', start);
            const std::string plain = text.substr(start, open - start);
            if (plain.find('}') != std::string::npos)
                throw CompileError(s->line, "'}' without '{' in SAYF");
            if (!plain.empty())
                s->parts.push_back(makeExpr(Expr::Kind::Str, plain, s->line));
            if (open == std::string::npos) break;
            const size_t close = text.find('}', open);
            if (close == std::string::npos)
                throw CompileError(s->line, "'{' is not closed in SAYF");
            s->parts.push_back(
                interpolation(text.substr(open + 1, close - open - 1), s->line));
            start = close + 1;
        }
        endLine();
        return s;
    }

    ExprPtr interpolation(const std::string& code, int line) {
        const size_t first = code.find_first_not_of(" \t");
        if (first == std::string::npos)
            throw CompileError(line, "empty {} in SAYF");
        try {
            std::vector<Token> inner = lex(code.substr(first));
            for (Token& t : inner) t.line = line;
            return Parser(inner).wholeExpression();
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

    ExprPtr comparison() {
        ExprPtr left = sum();
        if (atComparison()) {
            const Token& op = advance();
            left = binary(op, std::move(left), sum());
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
        if (check(TokenKind::Minus)) {
            const Token& op = advance();
            return unary(op, factor());
        }
        return primary();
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
            case TokenKind::StringLiteral:
                advance();
                return makeExpr(Expr::Kind::Str, t.text, t.line);
            case TokenKind::KwTrue:
            case TokenKind::KwFalse:
                advance();
                return makeExpr(Expr::Kind::Bool, t.text, t.line);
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
        advance();

        if (!check(TokenKind::LParen)) {
            if (isTypeToken(t.kind)) fail("expected '(' after " + t.text);
            return makeExpr(Expr::Kind::Name, t.text, t.line);
        }

        advance();  // (
        auto call = makeExpr(Expr::Kind::Call, t.text, t.line);
        if (!check(TokenKind::RParen)) {
            do {
                call->args.push_back(expression());
            } while (match(TokenKind::Comma));
        }
        expect(TokenKind::RParen, "')'");
        return call;
    }
};

}  // namespace

Program parse(const std::vector<Token>& tokens) {
    return Parser(tokens).program();
}