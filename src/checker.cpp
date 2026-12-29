// src/checker.cpp  -  type checker
#include "checker.hpp"

#include <unordered_map>

#include "lexer.hpp"

namespace {

bool isNumber(Type t) { return t == Type::Int || t == Type::Float; }

class Checker {
public:
    void run(Program& program) {
        // collect signatures first, so a task can be called before its definition
        for (const Task& t : program.tasks) {
            if (!tasks.emplace(t.name, &t).second)
                fail(t.line, "task '" + t.name + "' is defined twice");
        }
        for (const Stmt* s : declarations(program.statements))
            topLevelNames[s->name] = true;

        for (Task& t : program.tasks) {
            current = &t;
            scopes.assign(1, {});
            for (const Param& p : t.params) declare(t.line, p.name, p.type);
            block(t.body);
            if (t.returnType != Type::Void && !alwaysReturns(t.body))
                fail(t.line, "task '" + t.name + "' must RETURN " +
                                 typeName(t.returnType) + " on every path");
        }

        current = nullptr;
        scopes.assign(1, {});
        for (StmtPtr& s : program.statements) statement(*s);
    }

private:
    using Scope = std::unordered_map<std::string, Type>;
    std::unordered_map<std::string, const Task*> tasks;
    std::unordered_map<std::string, bool> topLevelNames;
    std::vector<Scope> scopes;
    const Task* current = nullptr;
    int loops = 0;

    [[noreturn]] static void fail(int line, const std::string& message) {
        throw CompileError(line, message);
    }

    static std::vector<const Stmt*> declarations(const Block& b) {
        std::vector<const Stmt*> result;
        for (const auto& s : b)
            if (s->kind == Stmt::Kind::VarDecl) result.push_back(s.get());
        return result;
    }

    static bool alwaysReturns(const Block& b) {
        for (const auto& s : b) {
            if (s->kind == Stmt::Kind::Return) return true;
            if (s->kind == Stmt::Kind::If && alwaysReturns(s->body) &&
                alwaysReturns(s->elseBody))
                return true;
        }
        return false;
    }

    const Type* find(const std::string& name) const {
        for (auto scope = scopes.rbegin(); scope != scopes.rend(); ++scope) {
            const auto it = scope->find(name);
            if (it != scope->end()) return &it->second;
        }
        return nullptr;
    }

    void declare(int line, const std::string& name, Type type) {
        if (find(name)) fail(line, "variable '" + name + "' already exists");
        scopes.back()[name] = type;
    }

    Type lookup(int line, const std::string& name) const {
        if (const Type* type = find(name)) return *type;
        if (current && topLevelNames.count(name))
            fail(line, "a TASK cannot read top-level variable '" + name +
                           "', pass it as a parameter");
        fail(line, "variable '" + name + "' is not declared");
    }

    void block(Block& b) {
        scopes.emplace_back();
        for (StmtPtr& s : b) statement(*s);
        scopes.pop_back();
    }

    void expectType(Expr& e, Type wanted, const std::string& what) {
        const Type got = value(e);
        if (got != wanted)
            fail(e.line, what + " must be " + typeName(wanted) + ", got " +
                             typeName(got));
    }

    void statement(Stmt& s) {
        switch (s.kind) {
            case Stmt::Kind::VarDecl:
                // check the value first: INT x = x is an error
                expectType(*s.expr, s.type, "value of '" + s.name + "'");
                declare(s.line, s.name, s.type);
                break;
            case Stmt::Kind::Assign: {
                const Type type = lookup(s.line, s.name);
                expectType(*s.expr, type, "value of '" + s.name + "'");
                if (s.op != "=" && !isNumber(type))
                    fail(s.line, s.op + " only works on INT and FLOAT");
                break;
            }
            case Stmt::Kind::If:
                expectType(*s.expr, Type::Bool, "IF condition");
                block(s.body);
                block(s.elseBody);
                break;
            case Stmt::Kind::While:
                expectType(*s.expr, Type::Bool, "WHILE condition");
                ++loops;
                block(s.body);
                --loops;
                break;
            case Stmt::Kind::For:
                expectType(*s.expr, Type::Int, "FOR limit");
                scopes.emplace_back();
                declare(s.line, s.name, Type::Int);
                ++loops;
                block(s.body);
                --loops;
                scopes.pop_back();
                break;
            case Stmt::Kind::Return:
                if (!current) fail(s.line, "RETURN is only allowed inside a TASK");
                if (current->returnType == Type::Void) {
                    if (s.expr) fail(s.line, "this TASK has no '->', so RETURN takes no value");
                } else {
                    if (!s.expr) fail(s.line, "RETURN needs a value");
                    expectType(*s.expr, current->returnType, "RETURN value");
                }
                break;
            case Stmt::Kind::Break:
            case Stmt::Kind::Continue:
                if (loops == 0)
                    fail(s.line, "BREAK and CONTINUE are only allowed inside a loop");
                break;
            case Stmt::Kind::Say:
                value(*s.expr);
                break;
            case Stmt::Kind::Sayf:
                for (ExprPtr& part : s.parts) value(*part);
                break;
            case Stmt::Kind::Expression:
                expression(*s.expr);  // a call, may return nothing
                break;
        }
    }

    // an expression that must produce a value
    Type value(Expr& e) {
        const Type type = expression(e);
        if (type == Type::Void)
            fail(e.line, "task '" + e.text + "' does not return a value");
        return type;
    }

    Type expression(Expr& e) {
        switch (e.kind) {
            case Expr::Kind::Int: return e.type = Type::Int;
            case Expr::Kind::Float: return e.type = Type::Float;
            case Expr::Kind::Str: return e.type = Type::Str;
            case Expr::Kind::Bool: return e.type = Type::Bool;
            case Expr::Kind::Name: return e.type = lookup(e.line, e.text);
            case Expr::Kind::Unary: return e.type = unary(e);
            case Expr::Kind::Binary: return e.type = binary(e);
            case Expr::Kind::Call: return e.type = call(e);
        }
        return Type::Void;
    }

    Type unary(Expr& e) {
        const Type type = value(*e.args[0]);
        if (e.text == "NOT") {
            if (type != Type::Bool) fail(e.line, "NOT needs BOOL");
        } else if (!isNumber(type)) {
            fail(e.line, "'-' needs INT or FLOAT");
        }
        return type;
    }

    Type binary(Expr& e) {
        const Type left = value(*e.args[0]);
        const Type right = value(*e.args[1]);
        const std::string& op = e.text;
        const std::string pair =
            std::string(typeName(left)) + " and " + typeName(right);

        if (left != right)
            fail(e.line, "'" + op + "' cannot mix " + pair + ", convert one side");
        if (op == "AND" || op == "OR") {
            if (left != Type::Bool) fail(e.line, op + " needs BOOL");
            return Type::Bool;
        }
        if (op == "==" || op == "!=") {
            if (left == Type::Str) fail(e.line, "comparing STR is not supported yet");
            return Type::Bool;
        }
        if (!isNumber(left)) fail(e.line, "'" + op + "' needs INT or FLOAT, got " + pair);
        if (op == "<" || op == ">" || op == "<=" || op == ">=") return Type::Bool;
        return left;
    }

    Type call(Expr& e) {
        if (e.text == "INT" || e.text == "FLOAT") {
            if (e.args.size() != 1) fail(e.line, e.text + "() takes 1 value");
            if (!isNumber(value(*e.args[0])))
                fail(e.line, e.text + "() needs INT or FLOAT");
            return e.text == "INT" ? Type::Int : Type::Float;
        }
        if (e.text == "STR" || e.text == "BOOL")
            fail(e.line, e.text + "() is not supported yet");

        const auto it = tasks.find(e.text);
        if (it == tasks.end()) fail(e.line, "task '" + e.text + "' is not defined");
        const Task& task = *it->second;
        if (e.args.size() != task.params.size())
            fail(e.line, "task '" + e.text + "' takes " +
                             std::to_string(task.params.size()) + " value(s), got " +
                             std::to_string(e.args.size()));
        for (size_t i = 0; i < e.args.size(); ++i)
            expectType(*e.args[i], task.params[i].type,
                       "parameter '" + task.params[i].name + "'");
        return task.returnType;
    }
};

}  // namespace

void check(Program& program) { Checker().run(program); }