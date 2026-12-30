// src/checker.cpp  -  type checker
#include "checker.hpp"

#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <unordered_map>

#include "lexer.hpp"

namespace {

// made only of number literals, so it can take the type of its destination
bool untyped(const Expr& e) {
    if (e.kind == Expr::Kind::Int || e.kind == Expr::Kind::Float) return true;
    if (e.kind == Expr::Kind::Unary) return e.text == "-" && untyped(*e.args[0]);
    if (e.kind != Expr::Kind::Binary) return false;
    const std::string& op = e.text;
    const bool math = op == "+" || op == "-" || op == "*" || op == "/" || op == "%";
    return math && untyped(*e.args[0]) && untyped(*e.args[1]);
}

class Checker {
public:
    void run(Program& program) {
        // collect signatures first, so a task can be called before its definition
        for (const Task& t : program.tasks) {
            if (t.name == "SLEEP") fail(t.line, "SLEEP is built in");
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
    struct Variable { Type type; bool constant; };
    using Scope = std::unordered_map<std::string, Variable>;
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
            // a SWITCH returns when every CASE and the DEFAULT do
            if (s->kind == Stmt::Kind::Switch && alwaysReturns(s->elseBody)) {
                bool all = true;
                for (const auto& c : s->body) all = all && alwaysReturns(c->body);
                if (all) return true;
            }
        }
        return false;
    }

    const Variable* find(const std::string& name) const {
        for (auto scope = scopes.rbegin(); scope != scopes.rend(); ++scope) {
            const auto it = scope->find(name);
            if (it != scope->end()) return &it->second;
        }
        return nullptr;
    }

    void declare(int line, const std::string& name, Type type,
                 bool constant = false) {
        if (find(name)) fail(line, "variable '" + name + "' already exists");
        scopes.back()[name] = {type, constant};
    }

    Type lookup(int line, const std::string& name) const {
        if (const Variable* variable = find(name)) return variable->type;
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
        const Type got = value(e, wanted);
        if (got != wanted)
            fail(e.line, what + " must be " + typeName(wanted) + ", got " +
                             typeName(got));
    }

    void statement(Stmt& s) {
        switch (s.kind) {
            case Stmt::Kind::VarDecl:
                // check the value first: INT x = x is an error
                expectType(*s.expr, s.type, "value of '" + s.name + "'");
                declare(s.line, s.name, s.type, s.constant);
                break;
            case Stmt::Kind::Assign: {
                const Type type = lookup(s.line, s.name);
                if (find(s.name)->constant)
                    fail(s.line, "'" + s.name + "' is constant (declared with !)");
                expectType(*s.expr, type, "value of '" + s.name + "'");
                if (s.op != "=" && !isNumber(type))
                    fail(s.line, s.op + " only works on numbers");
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
                expectType(*s.expr, Type::Int64, "FOR limit");
                scopes.emplace_back();
                declare(s.line, s.name, Type::Int64);
                ++loops;
                block(s.body);
                --loops;
                scopes.pop_back();
                break;
            case Stmt::Kind::Switch: {
                const Type subject = value(*s.expr);
                if (!isInteger(subject))
                    fail(s.line, std::string("SWITCH value must be an integer, got ") +
                                     typeName(subject));
                for (StmtPtr& c : s.body) {
                    expectType(*c->expr, subject, "CASE value");
                    block(c->body);
                }
                block(s.elseBody);
                break;
            }
            case Stmt::Kind::Case:
                break;  // handled by Switch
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
                for (ExprPtr& part : s.parts) value(*part);
                break;
            case Stmt::Kind::Expression:
                expression(*s.expr);  // a call, may return nothing
                break;
        }
    }

    // an expression that must produce a value
    // hint: the type wanted here, used only by number literals
    Type value(Expr& e, Type hint = Type::Void) {
        const Type type = expression(e, hint);
        if (type == Type::Void)
            fail(e.line, "task '" + e.text + "' does not return a value");
        return type;
    }

    Type expression(Expr& e, Type hint = Type::Void) {
        switch (e.kind) {
            case Expr::Kind::Int: return e.type = integer(e, hint, false);
            case Expr::Kind::Float: return e.type = decimal(e, hint);
            case Expr::Kind::Char: return e.type = Type::Char;
            case Expr::Kind::Str: return e.type = Type::Str;
            case Expr::Kind::Bool: return e.type = Type::Bool;
            case Expr::Kind::Name: return e.type = lookup(e.line, e.text);
            case Expr::Kind::Unary: return e.type = unary(e, hint);
            case Expr::Kind::Binary: return e.type = binary(e, hint);
            case Expr::Kind::Call: return e.type = call(e);
        }
        return Type::Void;
    }

    static Type integer(const Expr& e, Type hint, bool negative) {
        const Type type = isInteger(hint) ? hint : Type::Int64;
        const uint64_t number = std::strtoull(e.text.c_str(), nullptr, 10);
        const int bits = bitsOf(type);
        uint64_t limit;
        if (isUnsigned(type))
            limit = negative ? 0 : UINT64_MAX >> (64 - bits);
        else
            limit = (uint64_t{1} << (bits - 1)) - (negative ? 0 : 1);
        if (number > limit)
            fail(e.line, std::string(negative ? "-" : "") + e.text +
                             " does not fit in " + typeName(type));
        return type;
    }

    static Type decimal(const Expr& e, Type hint) {
        const Type type = isFloating(hint) ? hint : Type::Float64;
        const double number = std::strtod(e.text.c_str(), nullptr);
        if (!std::isfinite(number) || (type == Type::Float32 && number > FLT_MAX))
            fail(e.line, e.text + " does not fit in " + typeName(type));
        return type;
    }

    Type unary(Expr& e, Type hint) {
        Expr& operand = *e.args[0];
        if (e.text == "NOT") {
            if (value(operand) != Type::Bool) fail(e.line, "NOT needs BOOL");
            return Type::Bool;
        }
        if (operand.kind == Expr::Kind::Int)  // -128 fits in INT8, 128 does not
            return operand.type = integer(operand, hint, true);
        const Type type = value(operand, hint);
        if (!isSigned(type) && !isFloating(type))
            fail(e.line, std::string("'-' does not work on ") + typeName(type));
        return type;
    }

    Type binary(Expr& e, Type hint) {
        const std::string& op = e.text;
        const bool logic = op == "AND" || op == "OR";
        const bool compare = op == "==" || op == "!=" || op == "<" || op == ">" ||
                             op == "<=" || op == ">=";
        if (logic || compare) hint = Type::Void;

        // the side with a known type decides the type of the literals
        Expr& a = *e.args[0];
        Expr& b = *e.args[1];
        Type left, right;
        if (untyped(a) && !untyped(b)) {
            right = value(b, hint);
            left = value(a, right);
        } else {
            left = value(a, hint);
            right = value(b, left);
        }

        const std::string pair =
            std::string(typeName(left)) + " and " + typeName(right);
        if (left != right)
            fail(e.line, "'" + op + "' cannot mix " + pair + ", convert one side");
        if (logic) {
            if (left != Type::Bool) fail(e.line, op + " needs BOOL");
            return Type::Bool;
        }
        if (op == "==" || op == "!=") {
            if (left == Type::Str) fail(e.line, "comparing STR is not supported yet");
            return Type::Bool;
        }
        if (!isNumber(left)) fail(e.line, "'" + op + "' needs numbers, got " + pair);
        return compare ? Type::Bool : left;
    }

    Type call(Expr& e) {
        const Type target = typeFromName(e.text);
        if (isNumber(target)) {  // conversion such as INT8(x)
            if (e.args.size() != 1) fail(e.line, e.text + "() takes 1 value");
            if (!isNumber(value(*e.args[0], target)))
                fail(e.line, e.text + "() needs a number");
            return target;
        }
        if (target != Type::Void)
            fail(e.line, e.text + "() is not supported yet");

        if (e.text == "SLEEP") {
            if (e.args.size() != 1) fail(e.line, "SLEEP() takes 1 value");
            expectType(*e.args[0], Type::Float64, "SLEEP() seconds (write 1.0, not 1)");
            return Type::Void;
        }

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