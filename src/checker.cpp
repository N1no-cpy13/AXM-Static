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
    const bool math = op == "+" || op == "-" || op == "*" || op == "/" || op == "%";
    return (math || isBitOp(op)) && untyped(*e.args[0]) && untyped(*e.args[1]);
}

// FAIL("...") never continues
bool isFail(const Stmt& s) {
    return s.kind == Stmt::Kind::Expression && s.expr->kind == Expr::Kind::Call &&
           s.expr->text == "FAIL";
}

// code after this block is not reached through it
bool leaves(const Block& b) {
    for (const auto& s : b) {
        if (s->kind == Stmt::Kind::Return || s->kind == Stmt::Kind::Break ||
            s->kind == Stmt::Kind::Continue || isFail(*s))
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
        // collect signatures first, so a task can be called before its definition
        for (const Task& t : program.tasks) {
            if (t.name == "SLEEP" || t.name == "FAIL")
                fail(t.line, t.name + " is built in");
            if (!tasks.emplace(t.name, &t).second)
                fail(t.line, "CUE '" + t.name + "' is defined twice");
        }
        for (const Stmt* s : declarations(program.statements))
            topLevelNames[s->name] = true;

        for (Task& t : program.tasks) {
            current = &t;
            scopes.assign(1, {});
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
    struct Variable { Type type; bool constant; };
    using Scope = std::unordered_map<std::string, Variable>;
    std::unordered_map<std::string, const Task*> tasks;
    std::unordered_map<std::string, bool> topLevelNames;
    std::vector<Scope> scopes;
    const Task* current = nullptr;
    int loops = 0;
    Names checked;                    // nullable variables known to hold a value
    std::vector<std::string> killed;  // every time such knowledge was lost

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
            if (s->kind == Stmt::Kind::Return || isFail(*s)) return true;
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
                 bool constant = false) {
        if (find(name)) fail(line, "variable '" + name + "' already exists");
        scopes.back()[name] = {type, constant};
        checked.erase(name);
    }

    void popScope() {
        for (const auto& entry : scopes.back()) checked.erase(entry.first);
        scopes.pop_back();
    }

    Type lookup(int line, const std::string& name) const {
        if (const Variable* variable = find(name)) return variable->type;
        if (current && topLevelNames.count(name))
            fail(line, "a CUE cannot read top-level variable '" + name +
                           "', pass it as a parameter");
        fail(line, "variable '" + name + "' is not declared");
    }

    void block(Block& b) {
        scopes.emplace_back();
        for (StmtPtr& s : b) statement(*s);
        popScope();
    }

    static std::string mayBeNull(const Expr& e) {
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
                declare(s.line, s.name, s.type, s.constant);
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
                break;
            case Stmt::Kind::For: {
                // FOR (i IN n) counts; over a LIST, DICT, or STR it visits items,
                // keys, or characters, and INDEX names the position
                s.type = present(*s.expr, Type::Int64);
                const bool each = s.type.isList() || s.type.isDict() || s.type == Type::Str;
                if (!each && s.type != Type::Int64)
                    fail(s.line, "FOR needs an INT, LIST, DICT, or STR, got " + typeName(s.type));
                const Type item = s.type.isList()   ? s.type.element()
                                  : s.type.isDict() ? s.type.keyType()
                                  : each        ? Type(Type::Char)
                                                : s.type;
                if (!each && !s.indexName.empty())
                    fail(s.line, "INDEX only works when FOR runs over a LIST, DICT, or STR");
                loop([&] {
                    scopes.emplace_back();
                    declare(s.line, s.name, item);
                    if (!s.indexName.empty()) declare(s.line, s.indexName, Type::Int64);
                    block(s.body);
                    popScope();
                });
                break;
            }
            case Stmt::Kind::Switch: {
                const Type subject = present(*s.expr);
                if (!isInteger(subject) && subject != Type::Char && subject != Type::Str)
                    fail(s.line, "SWITCH needs an integer, CHAR, or STR, got " +
                                     typeName(subject));
                const Names before = checked;
                Names after;
                bool any = false;
                const auto branch = [&](Block& body) {
                    block(body);
                    if (!leaves(body)) after = any ? both(after, checked) : checked;
                    any = any || !leaves(body);
                };
                for (StmtPtr& c : s.body) {
                    checked = before;
                    expectType(*c->expr, subject, "CASE value");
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
                for (ExprPtr& part : s.parts)
                    present(*part);
                break;
            case Stmt::Kind::Expression:
                expression(*s.expr);  // a call, may return nothing
                break;
        }
    }

    void assign(Stmt& s) {
        Type type = lookup(s.line, s.name);
        if (find(s.name)->constant)
            fail(s.line, "'" + s.name + "' is constant (declared with !)");
        const bool wasNullable = type.nullable;
        const bool known = checked.count(s.name) > 0;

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
        const bool append = s.op == "+=" && type == Type::Str;
        if (s.op != "=" && isBitOp(s.op.substr(0, s.op.size() - 1))) {
            if (!isInteger(type)) fail(s.line, s.op + " only works on integers");
        } else if (s.op != "=" && !append && !isNumber(type))
            fail(s.line, s.op == "+=" ? "+= only works on numbers and STR"
                                      : s.op + " only works on numbers");
        expectType(*s.expr, type, "value of '" + s.name + "'");

        // storing something that may be NULL undoes an earlier check
        if (!s.target && s.op == "=" && wasNullable && s.expr->type.nullable) {
            checked.erase(s.name);
            killed.push_back(s.name);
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
            case Expr::Kind::Int: return e.type = integer(e, hint.notNull(), false);
            case Expr::Kind::Float: return e.type = decimal(e, hint.notNull());
            case Expr::Kind::Char: return e.type = Type::Char;
            case Expr::Kind::Str: return e.type = Type::Str;
            case Expr::Kind::Bool: return e.type = Type::Bool;
            case Expr::Kind::Name: {
                const Type declared = lookup(e.line, e.text);
                return e.type = checked.count(e.text) ? declared.notNull() : declared;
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
            case Expr::Kind::Call: return e.type = call(e);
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
                if (!untyped(*arg)) {
                    first = arg.get();
                    break;
                }
            item = value(*first);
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
            item = value(*e.args[1]);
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

    Type method(Expr& e) {
        Expr& target = *e.args[0];
        const Type source = present(target);
        const std::string& name = e.text;

        size_t wanted = 0;
        bool known = false, changes = false;
        if (source.isList()) {
            known = name == "LEN" || name == "PUSH" || name == "POP";
            changes = name == "PUSH" || name == "POP";
            wanted = name == "PUSH" ? 1 : 0;
        } else if (source.isDict()) {
            known = name == "LEN" || name == "HAS" || name == "REMOVE";
            changes = name == "REMOVE";
            wanted = name == "LEN" ? 0 : 1;
        } else if (source == Type::Str) {
            known = name == "LEN";
        } else {
            fail(e.line, "." + name + "() does not work on " + typeName(source));
        }
        if (!known) fail(e.line, typeName(source) + " has no method ." + name + "()");
        if (e.args.size() - 1 != wanted)
            fail(e.line, "." + name + "() takes " + std::to_string(wanted) + " value(s)");

        if (changes) {  // needs somewhere to keep the change
            const Expr* root = &target;  // a variable, or something inside one
            while (root->kind == Expr::Kind::Index &&
                   (root->args[0]->type.isList() || root->args[0]->type.isDict()))
                root = root->args[0].get();
            if (root->kind != Expr::Kind::Name)
                fail(e.line, "." + name + "() needs a variable");
            if (find(root->text)->constant)
                fail(e.line, "'" + root->text + "' is constant (declared with !)");
        }
        if (name == "LEN") return Type::Int64;
        if (name == "POP") return source.element();
        if (name == "PUSH") {
            expectType(*e.args[1], source.element(), "value of PUSH()");
            return Type::Void;
        }
        expectType(*e.args[1], source.keyType(), "DICT key");
        return name == "HAS" ? Type::Bool : Type::Void;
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
            if (present(operand) != Type::Bool) fail(e.line, "NOT needs BOOL");
            return Type::Bool;
        }
        if (operand.kind == Expr::Kind::Int)  // -128 fits in INT8, 128 does not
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

    Type binary(Expr& e, Type hint) {
        const std::string& op = e.text;
        const bool logic = op == "AND" || op == "OR";
        const bool compare = op == "==" || op == "!=" || op == "<" || op == ">" ||
                             op == "<=" || op == ">=";
        if (logic || compare) hint = Type::Void;

        Expr& a = *e.args[0];
        Expr& b = *e.args[1];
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
        if ((untyped(a) && !untyped(b)) || empty) {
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
            if (!equality) fail(e.line, "a LIST or DICT only works with == and !=");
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

    Type call(Expr& e) {
        const Type target = typeFromName(e.text);
        if (target == Type::Str) {  // STR(x)
            if (e.args.size() != 1) fail(e.line, "STR() takes 1 value");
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
            const Type from = present(*e.args[0], target);
            const bool code = from == Type::Char && isInteger(target);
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
            expectType(*e.args[0], Type::Float64, "SLEEP() seconds (write 1.0, not 1)");
            return Type::Void;
        }

        const auto it = tasks.find(e.text);
        if (it == tasks.end()) fail(e.line, "CUE '" + e.text + "' is not defined");
        const Task& task = *it->second;
        if (e.args.size() != task.params.size())
            fail(e.line, "CUE '" + e.text + "' takes " +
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