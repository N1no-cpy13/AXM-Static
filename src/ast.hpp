// src/ast.hpp
#pragma once
#include <memory>
#include <ostream>
#include <string>
#include <vector>

// A type is a base kind, optionally in a LIST or DICT, optionally nullable (?).
// Void: a CUE without "->"
// INT is Int64 and FLOAT is Float64
struct Type {
    enum Kind {
        Void,
        Int8, Int16, Int32, Int64,
        UInt8, UInt16, UInt32, UInt64,
        Float32, Float64,
        Bool, Char, Str
    };
    Kind kind;      // the item or value type for LIST and DICT
    int list;       // how many LIST( ) wrap kind, 0 for none
    bool nullable;  // may also hold NULL
    bool dict = false;  // DICT(key, kind)
    Kind key = Void;

    Type(Kind kind_ = Void, int list_ = 0, bool nullable_ = false)
        : kind(kind_), list(list_), nullable(nullable_) {}

    Type element() const { return Type(kind, list > 1 ? list - 1 : 0); }
    Type listOf() const { Type t = *this; ++t.list; t.nullable = false; return t; }
    Type keyType() const { return Type(key); }
    Type orNull() const { Type t = *this; t.nullable = true; return t; }
    Type notNull() const { Type t = *this; t.nullable = false; return t; }
    bool plain() const { return !list && !dict && !nullable; }
    // lives on the heap, so it has to be copied and freed
    bool managed() const { return list || dict || kind == Str; }
};

inline bool operator==(Type a, Type b) {
    return a.kind == b.kind && a.list == b.list && a.nullable == b.nullable &&
           a.dict == b.dict && a.key == b.key;
}
inline bool operator!=(Type a, Type b) { return !(a == b); }

inline bool isSigned(Type t) { return t.plain() && t.kind >= Type::Int8 && t.kind <= Type::Int64; }
inline bool isUnsigned(Type t) { return t.plain() && t.kind >= Type::UInt8 && t.kind <= Type::UInt64; }
inline bool isInteger(Type t) { return isSigned(t) || isUnsigned(t); }
inline bool isFloating(Type t) {
    return t.plain() && (t.kind == Type::Float32 || t.kind == Type::Float64);
}
inline bool isNumber(Type t) { return isInteger(t) || isFloating(t); }

// width of an integer type
inline int bitsOf(Type t) {
    if (t.kind == Type::Int8 || t.kind == Type::UInt8) return 8;
    if (t.kind == Type::Int16 || t.kind == Type::UInt16) return 16;
    if (t.kind == Type::Int32 || t.kind == Type::UInt32) return 32;
    return 64;
}

struct Expr;
using ExprPtr = std::unique_ptr<Expr>;

struct Expr {
    enum class Kind {
        Int, Float, Char, Str, Bool, Null, Name, Unary, Binary, Call,
        List,    // [a, b, c]
        Dict,    // {k1: v1, k2: v2}  args: k1, v1, k2, v2
        Index,   // args[0][args[1]]
        Method   // args[0].text(args[1...])
    };
    Kind kind;
    std::string text;           // literal, name, operator, function, or method
    std::vector<ExprPtr> args;  // operands, arguments, or list elements
    int line;
    Type type = Type::Void;     // filled by the checker
};

struct Stmt;
using StmtPtr = std::unique_ptr<Stmt>;
using Block = std::vector<StmtPtr>;

struct Stmt {
    enum class Kind {
        VarDecl, Assign, If, While, For, Return, Break, Continue,
        Say, Switch, Case, Expression
    };
    Kind kind;
    int line;
    Type type = Type::Void;      // VarDecl, or what For runs over
    bool constant = false;       // VarDecl written as INT!
    std::string name;            // VarDecl, Assign, For
    std::string op;              // Assign: =, +=, ...
    ExprPtr expr;                // value, condition, limit, or subject (null: bare RETURN)
    ExprPtr target;              // Assign: set for name[i] = ..., name[i][j] = ...
    std::vector<ExprPtr> parts;  // Say: everything to print, in order
    Block body;                  // Switch: the Case statements
    Block elseBody;              // If: ELSE or nested If for ELIF, Switch: DEFAULT
};

struct Param {
    Type type;
    std::string name;
};

struct Task {
    std::string name;
    std::vector<Param> params;
    Type returnType = Type::Void;
    Block body;
    int line;
};

struct Program {
    std::vector<Task> tasks;
    Block statements;  // top-level code, run in order
};

std::string typeName(Type type);
Type typeFromName(const std::string& name);  // Void if unknown
void printProgram(const Program& program, std::ostream& out);