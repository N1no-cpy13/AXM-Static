// src/checker.cpp  -  type checker
#include "checker.hpp"

#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <set>
#include <unordered_map>

#include "lexer.hpp"

namespace {

bool isBitOp(const std::string& op) {
    return op == "&" || op == "|" || op == "^" || op == "<<" || op == ">>";
}

// made only of number literals, so it can take the type of its destination
bool untyped(const Expr& e) {
    if (e.kind == Expr::Kind::Int || e.kind == Expr::Kind::Float) return true;
    if (e.kind == Expr::Kind::Unary) return (e.text == "-" || e.text == "~") && untyped(*e.args[0]);
    if (e.kind != Expr::Kind::Binary) return false;
    const std::string& op = e.text;
    const bool math = op == "+" || op == "-" || op == "*" || op == "/" || op == "%" ||
                      op == "**";
    return (math || isBitOp(op)) && untyped(*e.args[0]) && untyped(*e.args[1]);
}

// FAIL("...") and EXIT() never continue
bool isFail(const Stmt& s) {
    return s.kind == Stmt::Kind::Expression && s.expr->kind == Expr::Kind::Call &&
           (s.expr->text == "FAIL" || (s.expr->builtin && s.expr->text == "EXIT"));
}

// a BREAK that ends the loop this block is the body of
bool breaks(const Block& b) {
    for (const auto& s : b) {
        if (s->kind == Stmt::Kind::Break) return true;
        if (s->kind == Stmt::Kind::While || s->kind == Stmt::Kind::For) continue;
        if (breaks(s->body) || breaks(s->elseBody)) return true;
        if (s->kind == Stmt::Kind::Case && breaks(s->body)) return true;
    }
    return false;
}

// WHILE (TRUE) without BREAK: nothing after it is ever reached
bool endless(const Stmt& s) {
    return s.kind == Stmt::Kind::While && s.expr->kind == Expr::Kind::Bool &&
           s.expr->text == "TRUE" && !breaks(s.body);
}

// code after this block is not reached through it
bool leaves(const Block& b) {
    for (const auto& s : b) {
        if (s->kind == Stmt::Kind::Return || s->kind == Stmt::Kind::Break ||
            s->kind == Stmt::Kind::Continue || isFail(*s) || endless(*s))
            return true;
        if (s->kind == Stmt::Kind::Attempt && leaves(s->body) && leaves(s->elseBody))
            return true;
        if (s->kind == Stmt::Kind::If && leaves(s->body) && leaves(s->elseBody))
            return true;
    }
    return false;
}

using Names = std::set<std::string>;

Names both(const Names& a, const Names& b) {
    Names result;
    for (const auto& name : a)
        if (b.count(name)) result.insert(name);
    return result;
}

class Checker {
public:
    void run(Program& program) {
        math = program.loads.count("math") > 0;
        random = program.loads.count("random") > 0;
        system = program.loads.count("system") > 0;
        regex = program.loads.count("regex") > 0;
        clock = program.loads.count("time") > 0;
        spaces = program.namespaces;
        for (const auto& info : program.enums) {
            enumNames.insert(info->name);
        }

        // collect signatures first, so a task can be called before its definition
        for (const Task& t : program.tasks) {
            if (spaces.count(t.name))
                fail(t.line, t.name + " is already the name of a NAMESPACE");
            if (t.name == "SLEEP" || t.name == "FAIL" || t.name == "TYPE")
                fail(t.line, t.name + " is built in");
            entryPoint(t);
            if (enumNames.count(t.name))
                fail(t.line, t.name + " is already the name of an ENUM");
            if (!tasks.emplace(t.name, &t).second)
                fail(t.line, "CUE '" + t.name + "' is defined twice");
        }
        for (const std::string& name : declarations(program.statements))
            topLevelNames[name] = true;

        // top-level constants with a constant value are visible inside every CUE
        current = nullptr;
        scopes.assign(1, {});
        for (StmtPtr& s : program.statements) {
            if (s->kind != Stmt::Kind::VarDecl || !(s->constant || s->shared)) continue;
            const bool member = s->name.find('.') != std::string::npos;
            if (!fixed(*s->expr)) {
                if (!s->shared && !member) continue;  // an ordinary top-level constant
                fail(s->line, "'" + s->name + "' needs a start value that is known "
                              "without running the program");
            }
            s->global = true;
            statement(*s);
        }
        const Scope globals = scopes.front();

        // defaults are checked once and evaluated at each call that needs them
        for (Task& t : program.tasks)
            for (Param& p : t.params) {
                if (!p.value) continue;
                if (!fixed(*p.value))
                    fail(t.line, "the default of '" + p.name + "' must be known without "
                                 "running the program");
                expectType(*p.value, p.type, "default of '" + p.name + "'");
            }

        for (Task& t : program.tasks) {
            current = &t;
            scopes.assign(1, globals);
            scopes.emplace_back();
            checked.clear();
            for (const Param& p : t.params) declare(t.line, p.name, p.type);
            block(t.body);
            if (t.returnType != Type::Void && !alwaysReturns(t.body))
                fail(t.line, "CUE '" + t.name + "' must RETURN " +
                                 typeName(t.returnType) + " on every path");
        }

        current = nullptr;
        scopes.assign(1, {});
        checked.clear();
        for (StmtPtr& s : program.statements) statement(*s);
    }

private:
    struct Variable { Type type; bool constant; bool shared; };
    using Scope = std::unordered_map<std::string, Variable>;
    std::unordered_map<std::string, const Task*> tasks;
    std::unordered_map<std::string, bool> topLevelNames;
    std::vector<Scope> scopes;
    const Task* current = nullptr;
    int loops = 0;
    bool math = false, random = false, system = false, regex = false, clock = false;  // @LOAD
    const Expr* severalAllowed = nullptr;  // the call whose results are being taken
    std::set<std::string> spaces;
    std::set<std::string> enumNames;
    Names checked;                    // nullable variables known to hold a value
    std::vector<std::string> killed;  // every time such knowledge was lost

    [[noreturn]] static void fail(int line, const std::string& message) {
        throw CompileError(line, message);
    }

    // functions that exist only after their @LOAD
    static const char* moduleOf(const std::string& name) {
        static const std::set<std::string> inMath = {
            "ABS", "SIGN", "MIN", "MAX", "CLAMP", "POW", "GCD", "LCM",
            "SQRT", "CBRT", "HYPOT", "FLOOR", "CEIL", "ROUND", "TRUNC",
            "SIN", "COS", "TAN", "ASIN", "ACOS", "ATAN", "ATAN2",
            "EXP", "LOG", "LOG2", "LOG10"};
        static const std::set<std::string> inRandom = {
            "RANDOM", "RANDOM_FLOAT", "RANDOM_BOOL", "CHANCE",
            "CHOICE", "SAMPLE", "SHUFFLE", "SEED"};
        static const std::set<std::string> inSystem = {"INPUT", "EXIT", "ASSERT"};
        static const std::set<std::string> inRegex = {"MATCH", "FIND", "GROUPS", "REPLACE"};
        static const std::set<std::string> inTime = {
            "NOW", "YEAR", "MONTH", "DAY", "HOUR", "MINUTE", "SECOND", "CLOCK"};
        if (inTime.count(name)) return "time";
        if (inSystem.count(name)) return "system";
        if (inRegex.count(name)) return "regex";
        return inMath.count(name) ? "math" : inRandom.count(name) ? "random" : nullptr;
    }

    bool loaded(const std::string& module) const {
        return module == "math"     ? math
               : module == "system" ? system
               : module == "regex"  ? regex
               : module == "time"   ? clock
                                    : random;
    }

    // NAN, INF, and PI or E of <math>, unless the program has its own variable of that name
    bool builtinConstant(const std::string& name) const {
        const bool known = name == "NAN" || name == "INF" ||
                           (math && (name == "PI" || name == "E"));
        return known && !find(name) && !(current && topLevelNames.count(name));
    }

    // a value that is known without running the program
    bool fixed(const Expr& e) const {
        switch (e.kind) {
            case Expr::Kind::Name:
                return builtinConstant(e.text) || (find(e.text) && !find(e.text)->shared);
            case Expr::Kind::Index:
            case Expr::Kind::Method: return false;
            case Expr::Kind::Call:
                if (typeFromName(e.text) == Type::Void) return false;
                break;
            default: break;
        }
        for (const auto& arg : e.args)
            if (!fixed(*arg)) return false;
        return true;
    }

    // made only of number literals (PI and E count)
    bool flexible(const Expr& e) const {
        if (e.kind == Expr::Kind::Name && builtinConstant(e.text)) return true;
        if (e.kind == Expr::Kind::Unary)
            return (e.text == "-" || e.text == "~") && flexible(*e.args[0]);
        if (e.kind == Expr::Kind::Binary) {
            const std::string& op = e.text;
            const bool numeric = op == "+" || op == "-" || op == "*" || op == "/" ||
                                 op == "%" || op == "**" || isBitOp(op);
            return numeric && flexible(*e.args[0]) && flexible(*e.args[1]);
        }
        return untyped(e);
    }

    // literals with a decimal point somewhere, as in 2 * 2.5
    bool hasDecimal(const Expr& e) const {
        if (e.kind == Expr::Kind::Float) return true;
        if (e.kind == Expr::Kind::Name) return builtinConstant(e.text);
        if (e.kind != Expr::Kind::Unary && e.kind != Expr::Kind::Binary) return false;
        for (const auto& arg : e.args)
            if (hasDecimal(*arg)) return true;
        return false;
    }

    // values made only of literals: one decimal makes all of them FLOAT
    Type literalHint(const std::vector<const Expr*>& values, Type hint) const {
        if (isFloating(hint.notNull())) return hint;
        bool decimals = false;
        for (const Expr* v : values) {
            if (!flexible(*v)) return hint;
            decimals = decimals || hasDecimal(*v);
        }
        return decimals ? Type(Type::Float64) : hint;
    }

    // the entry point has one fixed shape
    void entryPoint(const Task& t) const {
        if (t.name != "main") return;
        if (t.params.size() != 1 || t.params[0].type != Type::listOf(Type::Str) ||
            t.params[0].value || t.returnType != Type::Int64)
            fail(t.line, "CUE main is the entry point, write it as "
                         "CUE main(LIST(STR) args) -> INT");
    }

    static std::vector<std::string> declarations(const Block& b) {
        std::vector<std::string> result;
        for (const auto& s : b) {
            if (s->kind == Stmt::Kind::VarDecl) result.push_back(s->name);
            for (const auto& target : s->targets) result.push_back(target.name);
        }
        return result;
    }

    static bool alwaysReturns(const Block& b) {
        for (const auto& s : b) {
            if (s->kind == Stmt::Kind::Return || isFail(*s) || endless(*s)) return true;
            if (s->kind == Stmt::Kind::Attempt && alwaysReturns(s->body) &&
                alwaysReturns(s->elseBody))
                return true;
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
                 bool constant = false, bool shared = false) {
        if (find(name)) fail(line, "variable '" + name + "' already exists");
        if (enumNames.count(name)) fail(line, "'" + name + "' is already the name of an ENUM");
        if (spaces.count(name)) fail(line, "'" + name + "' is already the name of a NAMESPACE");
        scopes.back()[name] = {type, constant, shared};
        checked.erase(name);
    }

    void popScope() {
        for (const auto& entry : scopes.back()) checked.erase(entry.first);
        scopes.pop_back();
    }

    Type lookup(int line, const std::string& name) const {
        if (const Variable* variable = find(name)) return variable->type;
        if (current && topLevelNames.count(name))
            fail(line, "a CUE cannot read '" + name + "': pass it as a parameter, "
                           "or make it a top-level constant with a constant value");
        fail(line, "variable '" + name + "' is not declared");
    }

    void block(Block& b) {
        scopes.emplace_back();
        for (StmtPtr& s : b) statement(*s);
        popScope();
    }

    static std::string mayBeNull(const Expr& e) {
        if (e.kind == Expr::Kind::Name && e.shared)
            return "SHARED '" + e.text + "' may be NULL and a CUE can change it, "
                   "copy it to a local variable and check that";
        const std::string what =
            e.kind == Expr::Kind::Name ? "'" + e.text + "'" : "this value";
        const std::string name = e.kind == Expr::Kind::Name ? e.text : "x";
        return what + " may be NULL, check it first with IF (" + name + " != NULL)";
    }

    void expectType(Expr& e, Type wanted, const std::string& what) {
        const Type got = value(e, wanted);
        if (got == wanted || (wanted.nullable && got == wanted.notNull())) return;
        if (got.nullable && got.notNull() == wanted) fail(e.line, mayBeNull(e));
        fail(e.line, what + " must be " + typeName(wanted) + ", got " +
                         typeName(got));
    }

    // a value that must not be NULL
    Type present(Expr& e, Type hint = Type::Void) {
        const Type type = value(e, hint);
        if (type.nullable) fail(e.line, mayBeNull(e));
        return type;
    }

    // which variables are known to hold a value when 'e' is TRUE / FALSE
    void facts(const Expr& e, Names& whenTrue, Names& whenFalse) const {
        if (e.kind == Expr::Kind::Unary && e.text == "NOT") {
            facts(*e.args[0], whenFalse, whenTrue);
        } else if (e.kind == Expr::Kind::Binary && (e.text == "AND" || e.text == "OR")) {
            Names at, af, bt, bf;
            facts(*e.args[0], at, af);
            facts(*e.args[1], bt, bf);
            if (e.text == "AND") {
                whenTrue.insert(at.begin(), at.end());
                whenTrue.insert(bt.begin(), bt.end());
            } else {
                whenFalse.insert(af.begin(), af.end());
                whenFalse.insert(bf.begin(), bf.end());
            }
        } else if (e.kind == Expr::Kind::Is) {
            // x IS INT? is also TRUE for NULL, so it proves nothing
            if (e.args[0]->kind == Expr::Kind::Name && !e.asked.nullable)
                whenTrue.insert(e.args[0]->text);
        } else if (e.kind == Expr::Kind::Binary && (e.text == "==" || e.text == "!=")) {
            const Expr* name = e.args[0].get();
            const Expr* null = e.args[1].get();
            if (name->kind == Expr::Kind::Null) std::swap(name, null);
            if (name->kind != Expr::Kind::Name || null->kind != Expr::Kind::Null) return;
            (e.text == "!=" ? whenTrue : whenFalse).insert(name->text);
        }
    }

    // a loop body runs again with whatever the previous round left behind,
    // so check until no more knowledge is lost
    template <class Body>
    void loop(Body body) {
        Names entry = checked;
        while (true) {
            checked = entry;
            const size_t before = killed.size();
            ++loops;
            body();
            --loops;
            Names next = entry;
            for (size_t i = before; i < killed.size(); ++i) next.erase(killed[i]);
            if (next == entry) break;
            entry = next;
        }
        checked = entry;
    }

    void statement(Stmt& s) {
        switch (s.kind) {
            case Stmt::Kind::VarDecl:
                // check the value first: INT x = x is an error
                expectType(*s.expr, s.type, "value of '" + s.name + "'");
                declare(s.line, s.name, s.type, s.constant, s.shared);
                // it starts with a real value, so there is nothing to check
                if (s.type.nullable && !s.shared && !s.expr->type.nullable)
                    checked.insert(s.name);
                break;
            case Stmt::Kind::Assign: assign(s); break;
            case Stmt::Kind::If: {
                expectType(*s.expr, Type::Bool, "IF condition");
                Names yes, no;
                facts(*s.expr, yes, no);
                const Names before = checked;
                checked.insert(yes.begin(), yes.end());
                block(s.body);
                const Names afterThen = checked;
                checked = before;
                checked.insert(no.begin(), no.end());
                block(s.elseBody);
                const bool thenLeaves = leaves(s.body);
                const bool elseLeaves = leaves(s.elseBody);
                if (thenLeaves && elseLeaves) checked = before;
                else if (elseLeaves) checked = afterThen;
                else if (!thenLeaves) checked = both(afterThen, checked);
                break;
            }
            case Stmt::Kind::While:
                loop([&] {
                    expectType(*s.expr, Type::Bool, "WHILE condition");
                    Names yes, no;
                    facts(*s.expr, yes, no);
                    checked.insert(yes.begin(), yes.end());
                    block(s.body);
                });
                if (!breaks(s.body)) {  // the loop only ends when the condition is FALSE
                    Names yes, no;
                    facts(*s.expr, yes, no);
                    checked.insert(no.begin(), no.end());
                }
                break;
            case Stmt::Kind::For: {
                // FOR (i IN n) counts; over a LIST, DICT, or STR it visits items,
                // keys, or characters, and INDEX names the position
                s.type = present(*s.expr, Type::Int64);
                if (s.start) {  // a..b counts from a up to, not including, b
                    expectType(*s.start, Type::Int64, "start of the range");
                    if (s.type != Type::Int64)
                        fail(s.line, "the end of a range must be INT, got " + typeName(s.type));
                }
                const bool each = s.type.isList() || s.type.isDict() || s.type == Type::Str;
                if (!each && s.type != Type::Int64)
                    fail(s.line, "FOR needs an INT, LIST, DICT, or STR, got " + typeName(s.type));
                const Type item = s.type.isList()   ? s.type.element()
                                  : s.type.isDict() ? s.type.keyType()
                                  : each        ? Type(Type::Char)
                                                : s.type;
                if (!each && !s.indexName.empty())
                    fail(s.line, "INDEX only works when FOR runs over a LIST, DICT, or STR");
                if (!s.valueName.empty() && !s.type.isDict())
                    fail(s.line, "FOR (key, value IN ...) needs a DICT, got " + typeName(s.type));
                if (s.stride) expectType(*s.stride, Type::Int64, "STEP");
                loop([&] {
                    scopes.emplace_back();
                    declare(s.line, s.name, item);
                    if (!s.valueName.empty()) declare(s.line, s.valueName, s.type.element());
                    if (!s.indexName.empty()) declare(s.line, s.indexName, Type::Int64);
                    block(s.body);
                    popScope();
                });
                break;
            }
            case Stmt::Kind::Switch: {
                const Type subject = present(*s.expr);
                if (!isInteger(subject) && subject != Type::Char && subject != Type::Str &&
                    !subject.isEnum())
                    fail(s.line, "SWITCH needs an integer, CHAR, STR, or ENUM, got " +
                                     typeName(subject));
                const Names before = checked;
                Names after;
                bool any = false;
                const auto branch = [&](Block& body) {
                    block(body);
                    if (!leaves(body)) after = any ? both(after, checked) : checked;
                    any = any || !leaves(body);
                };
                std::set<std::string> seen;
                for (StmtPtr& c : s.body) {
                    checked = before;
                    std::vector<Expr*> values{c->expr.get()};
                    for (const auto& more : c->values) values.push_back(more.get());
                    for (Expr* value : values) {
                    expectType(*value, subject, "CASE value");
                    const Expr* v = value;
                    const bool minus = v->kind == Expr::Kind::Unary && v->text == "-";
                    if (minus) v = v->args[0].get();
                    if ((v->kind == Expr::Kind::Int || v->kind == Expr::Kind::Char ||
                         v->kind == Expr::Kind::Str || v->kind == Expr::Kind::Enum) &&
                        !seen.insert((minus ? "-" : "+") + v->text).second)
                        fail(c->line, "this CASE value was already used, it can never run");
                    }
                    branch(c->body);
                }
                checked = before;
                branch(s.elseBody);
                checked = any ? after : before;
                break;
            }
            case Stmt::Kind::Case:
                break;  // handled by Switch
            case Stmt::Kind::Attempt: {
                // the error may come from any point in the body
                const Names before = checked;
                const size_t mark = killed.size();
                block(s.body);
                const Names afterBody = checked;
                checked = before;
                for (size_t i = mark; i < killed.size(); ++i) checked.erase(killed[i]);
                scopes.emplace_back();
                declare(s.line, s.name, Type::Str);
                declare(s.line, s.indexName, Type::Int64);
                block(s.elseBody);
                popScope();
                if (leaves(s.body)) {
                    if (leaves(s.elseBody)) checked = before;
                } else {
                    checked = leaves(s.elseBody) ? afterBody : both(afterBody, checked);
                }
                break;
            }
            case Stmt::Kind::Return:
                if (!current) fail(s.line, "RETURN is only allowed inside a CUE");
                if (current->returnType == Type::Void) {
                    if (s.expr) fail(s.line, "this CUE has no '->', so RETURN takes no value");
                } else if (current->returnType.isTuple()) {
                    const std::vector<Type>& parts = *current->returnType.parts;
                    if (!s.expr || s.values.size() + 1 != parts.size())
                        fail(s.line, "this CUE returns " + typeName(current->returnType) +
                                         ", so RETURN needs " + std::to_string(parts.size()) +
                                         " values");
                    expectType(*s.expr, parts[0], "RETURN value 1");
                    for (size_t i = 0; i < s.values.size(); ++i)
                        expectType(*s.values[i], parts[i + 1],
                                   "RETURN value " + std::to_string(i + 2));
                } else {
                    if (!s.expr) fail(s.line, "RETURN needs a value");
                    if (!s.values.empty())
                        fail(s.line, "this CUE returns one value, write -> (T, T) for several");
                    expectType(*s.expr, current->returnType, "RETURN value");
                }
                break;
            case Stmt::Kind::Break:
            case Stmt::Kind::Continue:
                if (loops == 0)
                    fail(s.line, "BREAK and CONTINUE are only allowed inside a loop");
                break;
            case Stmt::Kind::Say:
                for (ExprPtr& part : s.parts)
                    present(*part);
                break;
            case Stmt::Kind::Expression:
                severalAllowed = s.expr.get();  // the results may be thrown away
                expression(*s.expr);  // a call, may return nothing
                break;
            case Stmt::Kind::Unpack: unpack(s); break;
        }
    }

    // INT a, STR b = f();
    void unpack(Stmt& s) {
        Expr& source = *s.expr;
        const std::string only = "only a CUE that returns several values can fill "
                                 "several variables";
        if (source.kind != Expr::Kind::Call) fail(s.line, only);
        severalAllowed = &source;
        const Type got = expression(source);
        if (!got.isTuple()) fail(s.line, only);
        const std::vector<Type>& parts = *got.parts;
        if (parts.size() != s.targets.size())
            fail(s.line, "CUE '" + source.text + "' returns " + std::to_string(parts.size()) +
                             " values, not " + std::to_string(s.targets.size()));
        for (size_t i = 0; i < parts.size(); ++i) {
            const Stmt::Target& target = s.targets[i];
            if (parts[i] != target.type &&
                !(target.type.nullable && parts[i] == target.type.notNull()))
                fail(s.line, "'" + target.name + "' is " + typeName(target.type) +
                                 ", but this value is " + typeName(parts[i]));
            declare(s.line, target.name, target.type, target.constant);
            if (target.type.nullable && !parts[i].nullable) checked.insert(target.name);
        }
    }

    void assign(Stmt& s) {
        Type type = lookup(s.line, s.name);
        if (find(s.name)->constant)
            fail(s.line, "'" + s.name + "' is constant (declared with !)");
        const bool wasNullable = type.nullable;
        const bool known = checked.count(s.name) > 0 && !find(s.name)->shared;

        if (s.target) {
            type = expression(*s.target);  // the type of the item
            const Type holder = s.target->args[0]->type;
            if (holder == Type::Str)
                fail(s.line, "the characters of a STR cannot be changed");
        } else if (s.op != "=") {
            if (known) type = type.notNull();
            if (type.nullable)
                fail(s.line, "'" + s.name + "' may be NULL, check it first with IF (" +
                                 s.name + " != NULL)");
        }
        if (s.target && s.op != "=" && type.nullable)
            fail(s.line, "this item may be NULL, copy it to a variable and check it first");
        if (s.step && !isInteger(type))
            fail(s.line, "++ and -- only work on integers");
        const bool append = s.op == "+=" && type == Type::Str;
        if (s.op != "=" && isBitOp(s.op.substr(0, s.op.size() - 1))) {
            if (!isInteger(type)) fail(s.line, s.op + " only works on integers");
        } else if (s.op != "=" && !append && !isNumber(type))
            fail(s.line, s.op == "+=" ? "+= only works on numbers and STR"
                                      : s.op + " only works on numbers");
        expectType(*s.expr, type, "value of '" + s.name + "'");

        // storing a value counts as a check, storing what may be NULL undoes it
        if (!s.target && s.op == "=" && wasNullable) {
            if (s.expr->type.nullable) {
                checked.erase(s.name);
                killed.push_back(s.name);
            } else if (!find(s.name)->shared) {
                checked.insert(s.name);
            }
        }
    }

    // an expression that must produce a value
    // hint: the type wanted here, used only by number literals
    Type value(Expr& e, Type hint = Type::Void) {
        const Type type = expression(e, hint);
        if (type == Type::Void)
            fail(e.line, "'" + e.text + "' does not return a value");
        return type;
    }

    Type expression(Expr& e, Type hint = Type::Void) {
        switch (e.kind) {
            case Expr::Kind::Int:
                if (isFloating(hint.notNull())) {  // FLOAT f = 3;
                    e.kind = Expr::Kind::Float;
                    return e.type = decimal(e, hint.notNull());
                }
                return e.type = integer(e, hint.notNull(), false);
            case Expr::Kind::Float: return e.type = decimal(e, hint.notNull());
            case Expr::Kind::Char: return e.type = Type::Char;
            case Expr::Kind::Str: return e.type = Type::Str;
            case Expr::Kind::Bool: return e.type = Type::Bool;
            case Expr::Kind::Enum: return e.type;
            case Expr::Kind::Is: return e.type = isType(e);
            case Expr::Kind::Name: {
                if (builtinConstant(e.text)) {
                    e.kind = Expr::Kind::Float;
                    e.text = e.text == "PI"    ? "3.141592653589793"
                             : e.text == "E"   ? "2.718281828459045"
                             : e.text == "NAN" ? "nan"
                                               : "inf";
                    return e.type = decimal(e, hint.notNull());
                }
                const Type declared = lookup(e.line, e.text);
                e.shared = find(e.text)->shared;
                // a CUE call could set a SHARED variable to NULL after a check
                return e.type = checked.count(e.text) && !e.shared ? declared.notNull()
                                                                   : declared;
            }
            case Expr::Kind::Null:
                if (!hint.nullable)
                    fail(e.line, hint == Type::Void
                                     ? std::string("NULL is only allowed where a type with ? is expected")
                                     : typeName(hint) + " cannot be NULL, declare it as " +
                                           typeName(hint.orNull()));
                return e.type = hint;
            case Expr::Kind::List: return e.type = list(e, hint);
            case Expr::Kind::Dict: return e.type = dict(e, hint);
            case Expr::Kind::Index: return e.type = index(e);
            case Expr::Kind::Method: return e.type = method(e);
            case Expr::Kind::Text:
                for (ExprPtr& piece : e.args) present(*piece);
                return e.type = Type::Str;
            case Expr::Kind::Unary: return e.type = unary(e, hint);
            case Expr::Kind::Binary: return e.type = binary(e, hint);
            case Expr::Kind::Call: {
                const bool taken = severalAllowed == &e;
                e.type = call(e, hint);
                if (e.type.isTuple() && !taken)
                    fail(e.line, "CUE '" + e.text + "' returns " +
                                     std::to_string(e.type.parts->size()) +
                                     " values, take them with INT a, INT b = " + e.text + "(...)");
                return e.type;
            }
        }
        return Type::Void;
    }

    Type list(Expr& e, Type hint) {
        Type item = hint.isList() ? hint.element() : Type();
        if (item == Type::Void) {
            if (e.args.empty()) fail(e.line, "the type of [] is unknown here");
            // an item with a known type decides the type of the literals
            Expr* first = e.args[0].get();
            for (const auto& arg : e.args)
                if (!flexible(*arg)) {
                    first = arg.get();
                    break;
                }
            std::vector<const Expr*> items;
            for (const auto& arg : e.args) items.push_back(arg.get());
            item = value(*first, literalHint(items, Type()));
        }
        for (ExprPtr& arg : e.args) expectType(*arg, item, "list item");
        return Type::listOf(item);
    }

    // a DICT literal, or the type a variable or parameter asks for
    Type dict(Expr& e, Type hint) {
        Type key, item;
        if (hint.isDict()) {
            key = hint.keyType();
            item = hint.element();
        } else {
            if (e.args.empty()) fail(e.line, "the type of {} is unknown here");
            key = present(*e.args[0]);
            std::vector<const Expr*> values;
            for (size_t i = 1; i < e.args.size(); i += 2) values.push_back(e.args[i].get());
            item = value(*e.args[1], literalHint(values, Type()));
            if (key.managed() ? key != Type::Str : isFloating(key))
                fail(e.line, "a DICT key must be an integer, STR, CHAR, or BOOL");
        }
        for (size_t i = 0; i < e.args.size(); i += 2) {
            expectType(*e.args[i], key, "DICT key");
            expectType(*e.args[i + 1], item, "DICT value");
        }
        return Type::dictOf(key, item);
    }

    Type index(Expr& e) {
        const Type source = present(*e.args[0]);
        if (source.isDict()) {
            expectType(*e.args[1], source.keyType(), "DICT key");
            return source.element();
        }
        if (!source.isList() && source != Type::Str)
            fail(e.line, "[ ] only works on a LIST, DICT, or STR, got " + typeName(source));
        expectType(*e.args[1], Type::Int64, source.isList() ? "list index" : "STR index");
        return source.isList() ? source.element() : Type(Type::Char);
    }

    // the variable that a changing method or SHUFFLE() writes into
    void changeable(const Expr& target, const std::string& what) {
        const Expr* root = &target;  // a variable, or something inside one
        while (root->kind == Expr::Kind::Index &&
               (root->args[0]->type.isList() || root->args[0]->type.isDict()))
            root = root->args[0].get();
        if (root->kind != Expr::Kind::Name) fail(target.line, what + " needs a variable");
        if (find(root->text)->constant)
            fail(target.line, "'" + root->text + "' is constant (declared with !)");
    }

    static bool sortable(const Type& t) {
        return !t.nullable && (isNumber(t) || t == Type::Char || t == Type::Str ||
                               t == Type::Bool || t.isEnum());
    }

    // MAP(f), FILTER(f), and REDUCE(f, start) take the name of a CUE
    Type apply(Expr& e, const Type& source) {
        const std::string& name = e.text;
        const Type item = source.element();
        const bool reduce = name == "REDUCE";
        if (e.args.size() != (reduce ? 3u : 2u))
            fail(e.line, "." + name + "() takes " + (reduce ? "a CUE and a start value"
                                                            : "the name of a CUE"));
        const Expr& given = *e.args[1];
        const auto it = given.kind == Expr::Kind::Name ? tasks.find(given.text) : tasks.end();
        if (it == tasks.end()) fail(e.line, "." + name + "() needs the name of a CUE");
        const Task& task = *it->second;
        const size_t wanted = reduce ? 2 : 1;
        if (task.params.size() != wanted || task.params.back().type != item ||
            task.returnType == Type::Void || task.returnType.isTuple())
            fail(e.line, "." + name + "() needs a CUE that takes " +
                             (reduce ? "(the total, " + typeName(item) + ")" : typeName(item)) +
                             " and returns a value");
        if (name == "MAP") return Type::listOf(task.returnType);
        if (name == "FILTER") {
            if (task.returnType != Type::Bool) fail(e.line, "FILTER() needs a CUE that returns BOOL");
            return source;
        }
        if (task.params[0].type != task.returnType)
            fail(e.line, "REDUCE() needs the first parameter and the result to share a type");
        expectType(*e.args[2], task.returnType, "start value of REDUCE()");
        return task.returnType;
    }

    // SORT(f): f(a, b) is TRUE when a belongs before b
    Type sortBy(Expr& e, const Type& source) {
        const Type item = source.element();
        const Expr& given = *e.args[1];
        const auto it = given.kind == Expr::Kind::Name ? tasks.find(given.text) : tasks.end();
        const std::string wanted = ".SORT() needs a CUE that takes (" + typeName(item) + ", " +
                                   typeName(item) + ") and returns BOOL";
        if (it == tasks.end()) fail(e.line, wanted);
        const Task& task = *it->second;
        if (task.params.size() != 2 || task.params[0].type != item ||
            task.params[1].type != item || task.returnType != Type::Bool)
            fail(e.line, wanted);
        changeable(*e.args[0], ".SORT()");
        return Type::Void;
    }

    Type method(Expr& e) {
        Expr& target = *e.args[0];
        const Type source = present(target);
        const std::string& name = e.text;
        if (source.isList() && (name == "MAP" || name == "FILTER" || name == "REDUCE"))
            return apply(e, source);
        if (source.isList() && name == "SORT" && e.args.size() == 2)
            return sortBy(e, source);

        std::vector<Type> params;
        Type result = Type::Void;
        bool changes = false;
        const Type integer = Type::Int64, text = Type::Str, boolean = Type::Bool;
        const auto is = [&](std::initializer_list<const char*> names) {
            for (const char* n : names)
                if (name == n) return true;
            return false;
        };
        bool known = true;
        if (source.isList()) {
            const Type item = source.element();
            if (name == "LEN") result = integer;
            else if (name == "PUSH") { params = {item}; changes = true; }
            else if (name == "POP") { result = item; changes = true; }
            else if (name == "HAS") { params = {item}; result = boolean; }
            else if (is({"FIND", "COUNT"})) { params = {item}; result = integer; }
            else if (name == "INSERT") { params = {integer, item}; changes = true; }
            else if (name == "REMOVE") { params = {integer}; changes = true; }
            else if (name == "SLICE") { params = {integer, integer}; result = source; }
            else if (name == "SUM") {
                if (!isNumber(item)) fail(e.line, "SUM() needs numbers, not " + typeName(source));
                result = item;
            } else if (is({"MIN", "MAX"})) {
                if (!sortable(item))
                    fail(e.line, name + "() does not work on " + typeName(source));
                result = item;
            }
            else if (is({"REVERSE", "CLEAR"})) changes = true;
            else if (name == "EXTEND") { params = {source}; changes = true; }
            else if (name == "SORT") {
                if (!sortable(item))
                    fail(e.line, "SORT() does not work on " + typeName(source));
                changes = true;
            } else if (name == "JOIN") {
                if (item != Type::Str) fail(e.line, "JOIN() only works on LIST(STR)");
                params = {text};
                result = text;
            } else known = false;
        } else if (source.isDict()) {
            if (name == "LEN") result = integer;
            else if (name == "HAS") { params = {source.keyType()}; result = boolean; }
            else if (name == "REMOVE") { params = {source.keyType()}; changes = true; }
            else if (name == "KEYS") result = Type::listOf(source.keyType());
            else if (name == "VALUES") result = Type::listOf(source.element());
            else if (name == "CLEAR") changes = true;
            else known = false;
        } else if (source == Type::Str) {
            if (name == "LEN") result = integer;
            else if (is({"HAS", "STARTS_WITH", "ENDS_WITH"})) { params = {text}; result = boolean; }
            else if (name == "FIND" && e.args.size() == 3) {  // FIND(part, start)
                params = {text, integer};
                result = integer;
            }
            else if (is({"FIND", "COUNT"})) { params = {text}; result = integer; }
            else if (is({"PAD_LEFT", "PAD_RIGHT"})) { params = {integer, text}; result = text; }
            else if (name == "SLICE") { params = {integer, integer}; result = text; }
            else if (name == "SPLIT") { params = {text}; result = Type::listOf(text); }
            else if (name == "REPLACE") { params = {text, text}; result = text; }
            else if (name == "REPEAT") { params = {integer}; result = text; }
            else if (is({"UPPER", "LOWER", "TRIM", "REVERSE"})) result = text;
            else known = false;
        } else {
            fail(e.line, "." + name + "() does not work on " + typeName(source));
        }
        if (!known) fail(e.line, typeName(source) + " has no method ." + name + "()");
        if (e.args.size() - 1 != params.size())
            fail(e.line, "." + name + "() takes " + std::to_string(params.size()) + " value(s)");
        if (changes) changeable(target, "." + name + "()");
        for (size_t i = 0; i < params.size(); ++i)
            expectType(*e.args[i + 1], params[i], "value of " + name + "()");
        return result;
    }

    void count(const Expr& e, size_t wanted) const {
        if (e.args.size() != wanted)
            fail(e.line, e.text + "() takes " + std::to_string(wanted) + " value(s)");
    }

    // several values that must share one type, such as MIN(a, b)
    Type same(Expr& e, Type hint) {
        Expr* first = e.args[0].get();
        for (const auto& arg : e.args)
            if (!flexible(*arg)) {
                first = arg.get();
                break;
            }
        std::vector<const Expr*> values;
        for (const auto& arg : e.args) values.push_back(arg.get());
        const Type type = present(*first, literalHint(values, hint));
        for (const auto& arg : e.args) expectType(*arg, type, "value of " + e.text + "()");
        return type;
    }

    // the functions of @LOAD <math> and @LOAD <random>
    Type builtin(Expr& e, Type hint) {
        const std::string& name = e.text;
        e.builtin = true;
        const std::string module = moduleOf(name);
        if (module == "time") {
            count(e, 0);
            return name == "CLOCK" ? Type::Float64 : Type::Int64;
        }
        if (module == "system") {
            if (name == "INPUT") {
                if (e.args.size() > 1) fail(e.line, "INPUT() takes an optional prompt");
                if (!e.args.empty()) expectType(*e.args[0], Type::Str, "INPUT() prompt");
                return Type::Str;
            }
            if (name == "EXIT") {
                if (e.args.size() > 1) fail(e.line, "EXIT() takes an optional code");
                if (!e.args.empty()) expectType(*e.args[0], Type::Int64, "EXIT() code");
                return Type::Void;
            }
            if (e.args.empty() || e.args.size() > 2)
                fail(e.line, "ASSERT() takes a condition and an optional message");
            expectType(*e.args[0], Type::Bool, "ASSERT() condition");
            if (e.args.size() == 2) expectType(*e.args[1], Type::Str, "ASSERT() message");
            return Type::Void;
        }
        if (module == "regex") {
            count(e, name == "REPLACE" ? 3 : 2);
            for (const auto& arg : e.args) expectType(*arg, Type::Str, name + "() value");
            if (name == "MATCH") return Type::Bool;
            if (name == "REPLACE") return Type::Str;
            return Type::listOf(Type::Str);
        }
        hint = hint.notNull();
        const Type floatHint = isFloating(hint) ? hint : Type(Type::Float64);
        const auto wrong = [&](const std::string& wanted, const Type& got) {
            fail(e.line, name + "() needs " + wanted + ", got " + typeName(got));
        };
        const auto numbers = [&](size_t n) {
            count(e, n);
            const Type type = same(e, hint);
            if (!isNumber(type)) wrong("a number", type);
            return type;
        };
        const auto floats = [&](size_t n) {
            count(e, n);
            const Type type = same(e, floatHint);
            if (!isFloating(type)) wrong("FLOAT", type);
            return type;
        };
        const auto integers = [&](size_t n) {
            count(e, n);
            const Type type = same(e, hint);
            if (!isInteger(type)) wrong("integers", type);
            return type;
        };

        if (name == "ABS") return numbers(1);
        if (name == "SIGN") {
            count(e, 1);
            const Type type = present(*e.args[0]);
            if (!isNumber(type)) wrong("a number", type);
            return Type::Int64;
        }
        if (name == "MIN" || name == "MAX") return numbers(2);
        if (name == "CLAMP") return numbers(3);
        if (name == "POW") return numbers(2);
        if (name == "GCD" || name == "LCM") return integers(2);
        if (name == "HYPOT" || name == "ATAN2") return floats(2);
        if (std::string(moduleOf(name)) == "math") return floats(1);

        if (name == "RANDOM") return integers(2);
        if (name == "RANDOM_FLOAT") {
            if (e.args.empty()) return floatHint;
            return floats(2);
        }
        if (name == "RANDOM_BOOL") {
            count(e, 0);
            return Type::Bool;
        }
        if (name == "CHANCE") {
            count(e, 1);
            expectType(*e.args[0], Type::Float64, "CHANCE() probability");
            return Type::Bool;
        }
        if (name == "SEED") {
            count(e, 1);
            expectType(*e.args[0], Type::Int64, "SEED() value");
            return Type::Void;
        }
        if (name == "CHOICE") {
            count(e, 1);
            const Type from = present(*e.args[0]);
            if (from == Type::Str) return Type::Char;
            if (!from.isList()) wrong("a LIST or STR", from);
            return from.element();
        }
        if (name == "SHUFFLE") {
            count(e, 1);
            const Type from = present(*e.args[0]);
            if (!from.isList()) wrong("a LIST", from);
            changeable(*e.args[0], "SHUFFLE()");
            return Type::Void;
        }
        count(e, 2);  // SAMPLE(list, n)
        const Type from = present(*e.args[0]);
        if (!from.isList()) wrong("a LIST", from);
        expectType(*e.args[1], Type::Int64, "SAMPLE() size");
        return from;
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
        if (e.text == "nan" || e.text == "inf") return type;  // NAN and INF
        const double number = std::strtod(e.text.c_str(), nullptr);
        if (!std::isfinite(number) || (type == Type::Float32 && number > FLT_MAX))
            fail(e.line, e.text + " does not fit in " + typeName(type));
        return type;
    }

    Type unary(Expr& e, Type hint) {
        Expr& operand = *e.args[0];
        if (e.text == "NOT") {
            if (present(operand) != Type::Bool) fail(e.line, "NOT needs BOOL");
            return Type::Bool;
        }
        if (operand.kind == Expr::Kind::Int && !isFloating(hint.notNull()))  // -128 fits in INT8
            return operand.type = integer(operand, hint.notNull(), true);
        const Type type = present(operand, hint);
        if (e.text == "~") {
            if (!isInteger(type)) fail(e.line, "'~' needs an integer, got " + typeName(type));
            return type;
        }
        if (!isSigned(type) && !isFloating(type))
            fail(e.line, "'-' does not work on " + typeName(type));
        return type;
    }

    // a ?? b: a may be NULL, b replaces it; b is only run in that case
    Type coalesce(Expr& e, Type hint) {
        Expr& a = *e.args[0];
        Expr& b = *e.args[1];
        if (a.kind == Expr::Kind::Null) fail(e.line, "'?\?' needs a value on the left, not NULL");
        const Type left = value(a, hint.notNull() == Type::Void ? hint : hint.orNull());
        const Names before = checked;
        const Type right = value(b, left.notNull());
        checked = before;
        if (right.notNull() != left.notNull())
            fail(e.line, "'?\?' needs the same type on both sides, got " + typeName(left) +
                             " and " + typeName(right));
        return right.nullable && left.nullable ? left : left.notNull();
    }

    Type binary(Expr& e, Type hint) {
        const std::string& op = e.text;
        if (op == "??") return coalesce(e, hint);
        const bool logic = op == "AND" || op == "OR";
        const bool compare = op == "==" || op == "!=" || op == "<" || op == ">" ||
                             op == "<=" || op == ">=";
        if (logic || compare) hint = Type::Void;

        Expr& a = *e.args[0];
        Expr& b = *e.args[1];
        if (!logic) hint = literalHint({&a, &b}, hint);
        if (a.kind == Expr::Kind::Null || b.kind == Expr::Kind::Null)
            return nullTest(e);

        // AND / OR: the right side only runs when the left side did not decide
        const Names before = checked;
        if (logic) {
            if (present(a) != Type::Bool) fail(e.line, op + " needs BOOL");
            Names yes, no;
            facts(a, yes, no);
            const Names& add = op == "AND" ? yes : no;
            checked.insert(add.begin(), add.end());
            const Type right = present(b);
            checked = before;
            if (right != Type::Bool) fail(e.line, op + " needs BOOL");
            return Type::Bool;
        }

        // the side with a known type decides the type of the literals
        Type left, right;
        // numbers and empty [] or {} take their type from the other side
        const bool empty = (a.kind == Expr::Kind::List || a.kind == Expr::Kind::Dict) &&
                           a.args.empty();
        if ((flexible(a) && !flexible(b)) || empty) {
            right = present(b, hint);
            left = present(a, right);
        } else {
            left = present(a, hint);
            right = present(b, left);
        }

        const std::string pair = typeName(left) + " and " + typeName(right);
        if (left != right)
            fail(e.line, "'" + op + "' cannot mix " + pair + ", convert one side");
        const bool equality = op == "==" || op == "!=";
        if (left.isList() || left.isDict()) {
            if (!equality && !(compare && ordered(left)))
                fail(e.line, compare
                                 ? typeName(left) + " has no order, only == and !="
                                 : std::string("a LIST or DICT cannot be used with '") + op + "'");
            return Type::Bool;
        }
        if (equality || (compare && (left == Type::Str || left == Type::Char)))
            return Type::Bool;
        if (op == "+" && left == Type::Str) return Type::Str;
        if (isBitOp(op)) {
            if (!isInteger(left)) fail(e.line, "'" + op + "' needs integers, got " + pair);
            return left;
        }
        if (!isNumber(left)) fail(e.line, "'" + op + "' needs numbers, got " + pair);
        return compare ? Type::Bool : left;
    }

    // a LIST can be ordered when its items can
    // a DICT is ordered by its sorted keys and their values
    static bool ordered(const Type& t) {
        return (t.isList() || t.isDict()) &&
               (sortable(t.element()) ||
                (!t.element().nullable && ordered(t.element())));
    }

    // x IS INT: the type is fixed, only NULL is decided while running
    Type isType(Expr& e) {
        Expr& subject = *e.args[0];
        const Type type = value(subject);
        if (e.asked.nullable && !type.nullable && type == e.asked.notNull())
            subject.type = type;
        return Type::Bool;
    }

    Type nullTest(Expr& e) {
        if (e.text != "==" && e.text != "!=")
            fail(e.line, "NULL only works with == and !=");
        const bool leftNull = e.args[0]->kind == Expr::Kind::Null;
        Expr& other = *e.args[leftNull ? 1 : 0];
        if (other.kind == Expr::Kind::Null) fail(e.line, "comparing NULL with NULL is pointless");
        if (other.kind == Expr::Kind::Name) other.type = lookup(other.line, other.text);
        else value(other);
        if (!other.type.nullable)
            fail(e.line, typeName(other.type) + " can never be NULL");
        e.args[leftNull ? 0 : 1]->type = other.type;
        return Type::Bool;
    }

    // f(1, c: 3): values without a name come first, in order
    Type namedCall(Expr& e, const Task& task) {
        std::vector<bool> given(task.params.size(), false);
        bool naming = false;
        e.slots.clear();
        for (size_t i = 0; i < e.args.size(); ++i) {
            size_t slot = i;
            if (!e.names[i].empty()) {
                naming = true;
                slot = 0;
                while (slot < task.params.size() && task.params[slot].name != e.names[i]) ++slot;
                if (slot == task.params.size())
                    fail(e.line, "CUE '" + e.text + "' has no parameter '" + e.names[i] + "'");
            } else if (naming) {
                fail(e.line, "a value without a name cannot follow a named one");
            } else if (i >= task.params.size()) {
                fail(e.line, "CUE '" + e.text + "' got too many values");
            }
            if (given[slot])
                fail(e.line, "parameter '" + task.params[slot].name + "' is given twice");
            given[slot] = true;
            e.slots.push_back(slot);
            expectType(*e.args[i], task.params[slot].type,
                       "parameter '" + task.params[slot].name + "'");
        }
        for (size_t i = 0; i < task.params.size(); ++i)
            if (!given[i] && !task.params[i].value)
                fail(e.line, "CUE '" + e.text + "' needs a value for '" + task.params[i].name + "'");
        return task.returnType;
    }

    Type call(Expr& e, Type hint) {
        const Type target = typeFromName(e.text);
        if (target == Type::Str) {  // STR(x)
            if (e.args.size() == 2) {  // STR(x, digits)
                const bool literal = flexible(*e.args[0]);
                const Type given = present(*e.args[0], literal ? Type(Type::Float64) : Type());
                if (!isFloating(given))
                    fail(e.line, "STR() with digits needs a FLOAT, got " + typeName(given));
                expectType(*e.args[1], Type::Int64, "STR() digits");
                return target;
            }
            if (e.args.size() != 1) fail(e.line, "STR() takes a value, and digits for a FLOAT");
            const Type from = present(*e.args[0]);
            if (from == Type::Str) fail(e.line, "STR() of a STR does nothing");
            return target;
        }
        if (target == Type::Char) {  // CHAR(65)
            if (e.args.size() != 1) fail(e.line, "CHAR() takes 1 value");
            const Type from = present(*e.args[0]);
            if (!isInteger(from))
                fail(e.line, "CHAR() needs an integer, got " + typeName(from));
            return target;
        }
        if (isNumber(target)) {  // INT8(x), INT("42"), INT('a')
            if (e.args.size() != 1) fail(e.line, e.text + "() takes 1 value");
            // FLOAT(7 / 2) converts the result of an integer division
            const bool whole = isFloating(target) && !hasDecimal(*e.args[0]);
            const Type from = present(*e.args[0], whole ? Type() : target);
            const bool code = (from == Type::Char || from.isEnum()) && isInteger(target);
            if (!isNumber(from) && from != Type::Str && !code)
                fail(e.line, e.text + "() cannot convert " + typeName(from));
            return target;
        }
        if (target != Type::Void)
            fail(e.line, e.text + "() is not supported yet");

        if (e.text == "FAIL") {
            if (e.args.size() != 1) fail(e.line, "FAIL() takes 1 value");
            expectType(*e.args[0], Type::Str, "FAIL() message");
            return Type::Void;
        }

        if (e.text == "SLEEP") {
            if (e.args.size() != 1) fail(e.line, "SLEEP() takes 1 value");
            expectType(*e.args[0], Type::Float64, "SLEEP() seconds");
            return Type::Void;
        }

        if (e.text == "TYPE") {
            if (e.args.size() != 1) fail(e.line, "TYPE() takes 1 value");
            value(*e.args[0]);
            e.builtin = true;
            return Type::Str;
        }

        const auto it = tasks.find(e.text);
        bool named = false;
        for (const std::string& name : e.names) named = named || !name.empty();
        if (named && it == tasks.end())
            fail(e.line, "names such as 'a: 1' only work with your own CUEs, not " + e.text + "()");
        if (it == tasks.end()) {
            if (const char* module = moduleOf(e.text)) {
                if (!loaded(module))
                    fail(e.line, e.text + "() needs @LOAD <" + module + "> at the start of the file");
                return builtin(e, hint);
            }
            fail(e.line, "CUE '" + e.text + "' is not defined");
        }
        const Task& task = *it->second;
        if (named) return namedCall(e, task);
        size_t required = 0;
        while (required < task.params.size() && !task.params[required].value) ++required;
        if (e.args.size() < required || e.args.size() > task.params.size())
            fail(e.line, "CUE '" + e.text + "' takes " +
                             (required == task.params.size()
                                  ? std::to_string(required)
                                  : std::to_string(required) + " to " +
                                        std::to_string(task.params.size())) +
                             " value(s), got " +
                             std::to_string(e.args.size()));
        for (size_t i = 0; i < e.args.size(); ++i)
            expectType(*e.args[i], task.params[i].type,
                       "parameter '" + task.params[i].name + "'");
        return task.returnType;
    }
};

}  // namespace

void check(Program& program) { Checker().run(program); }