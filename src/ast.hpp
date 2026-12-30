// src/ast.hpp
#pragma once
#include <memory>
#include <ostream>
#include <string>
#include <vector>

// Void: a TASK without "->"
// INT is Int64 and FLOAT is Float64
enum class Type {
    Void,
    Int8, Int16, Int32, Int64,
    UInt8, UInt16, UInt32, UInt64,
    Float32, Float64,
    Bool, Char, Str
};

inline bool isSigned(Type t) { return t >= Type::Int8 && t <= Type::Int64; }
inline bool isUnsigned(Type t) { return t >= Type::UInt8 && t <= Type::UInt64; }
inline bool isInteger(Type t) { return isSigned(t) || isUnsigned(t); }
inline bool isFloating(Type t) { return t == Type::Float32 || t == Type::Float64; }
inline bool isNumber(Type t) { return isInteger(t) || isFloating(t); }

// width of an integer type
inline int bitsOf(Type t) {
    if (t == Type::Int8 || t == Type::UInt8) return 8;
    if (t == Type::Int16 || t == Type::UInt16) return 16;
    if (t == Type::Int32 || t == Type::UInt32) return 32;
    return 64;
}

struct Expr;
using ExprPtr = std::unique_ptr<Expr>;

struct Expr {
    enum class Kind { Int, Float, Char, Str, Bool, Name, Unary, Binary, Call };
    Kind kind;
    std::string text;           // literal, name, operator, or called function
    std::vector<ExprPtr> args;  // operands or call arguments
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
    Type type = Type::Void;      // VarDecl
    bool constant = false;       // VarDecl written as INT!
    std::string name;            // VarDecl, Assign, For
    std::string op;              // Assign: =, +=, ...
    ExprPtr expr;                // value, condition, limit, or subject (null: bare RETURN)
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

const char* typeName(Type type);
Type typeFromName(const std::string& name);  // Void if unknown
void printProgram(const Program& program, std::ostream& out);