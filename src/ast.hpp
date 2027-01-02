// src/ast.hpp
#pragma once
#include <memory>
#include <ostream>
#include <set>
#include <string>
#include <vector>

// A type is a base kind, possibly nullable (written with ?).
// LIST and DICT describe their content with another Type, so they nest freely.
// Void: a CUE without "->". INT is Int64 and FLOAT is Float64.
// ENUM Name { A, B, C }
struct EnumInfo {
    std::string name;
    std::vector<std::string> members;
    std::vector<long long> values;  // the number behind each member
    int line;
};

struct Type {
    enum Kind {
        Void,
        Int8, Int16, Int32, Int64,
        UInt8, UInt16, UInt32, UInt64,
        Float32, Float64,
        Bool, Char, Str,
        List, Dict, Enum,
        Tuple  // only as the result of a CUE: -> (INT, STR)
    };
    Kind kind;
    bool nullable = false;             // may also hold NULL
    Kind key = Void;                   // DICT key
    std::shared_ptr<const Type> item;  // LIST item or DICT value
    std::shared_ptr<const EnumInfo> enumeration;  // of an ENUM, or of a DICT key
    std::shared_ptr<const std::vector<Type>> parts;  // of a Tuple

    Type(Kind kind_ = Void) : kind(kind_) {}

    static Type listOf(const Type& item_) {
        Type t(List);
        t.item = std::make_shared<const Type>(item_);
        return t;
    }
    static Type dictOf(const Type& key_, const Type& value_) {
        Type t(Dict);
        t.key = key_.kind;
        t.enumeration = key_.enumeration;
        t.item = std::make_shared<const Type>(value_);
        return t;
    }

    static Type enumOf(std::shared_ptr<const EnumInfo> info) {
        Type t(Enum);
        t.enumeration = std::move(info);
        return t;
    }

    static Type tupleOf(std::vector<Type> parts_);

    bool isTuple() const { return kind == Tuple; }
    bool isEnum() const { return kind == Enum; }
    bool isList() const { return kind == List; }
    bool isDict() const { return kind == Dict; }
    Type element() const { return *item; }
    Type keyType() const {
        Type t(key);
        t.enumeration = enumeration;
        return t;
    }
    Type orNull() const { Type t = *this; t.nullable = true; return t; }
    Type notNull() const { Type t = *this; t.nullable = false; return t; }
    bool plain() const { return !nullable; }
    // lives on the heap, so it has to be copied and freed
    bool managed() const { return kind == Str || kind == List || kind == Dict; }
};

inline Type Type::tupleOf(std::vector<Type> parts_) {
    Type t(Tuple);
    t.parts = std::make_shared<const std::vector<Type>>(std::move(parts_));
    return t;
}

bool operator==(const Type& a, const Type& b);
inline bool operator==(const Type& a, const Type& b) {
    if (a.kind != b.kind || a.nullable != b.nullable || a.key != b.key || a.enumeration != b.enumeration)
        return false;
    if (a.parts || b.parts) {
        if (!a.parts || !b.parts || a.parts->size() != b.parts->size()) return false;
        for (size_t i = 0; i < a.parts->size(); ++i)
            if (!((*a.parts)[i] == (*b.parts)[i])) return false;
    }
    if (!a.item || !b.item) return !a.item && !b.item;
    return *a.item == *b.item;
}
inline bool operator!=(const Type& a, const Type& b) { return !(a == b); }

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
        Method,  // args[0].text(args[1...])
        Text,    // "a {x} b": the pieces to join
        Enum,    // Color.RED: text is its number
        Is       // args[0] IS asked
    };
    Kind kind;
    std::string text;           // literal, name, operator, function, or method
    std::vector<ExprPtr> args;  // operands, arguments, or list elements
    int line;
    Type type = Type::Void;     // filled by the checker
    bool shared = false;        // Name of a SHARED variable, filled by the checker
    bool builtin = false;       // Call of a built-in function, filled by the checker
    Type asked = Type::Void;    // Is: the type after IS
    std::vector<std::string> names;  // Call: "a" in f(a: 1), empty for the others
    std::vector<size_t> slots;       // Call with names: the parameter of each value
};

struct Stmt;
using StmtPtr = std::unique_ptr<Stmt>;
using Block = std::vector<StmtPtr>;

struct Stmt {
    enum class Kind {
        VarDecl, Assign, If, While, For, Return, Break, Continue,
        Say, Switch, Case, Attempt, Expression,
        Unpack  // INT a, STR b = f();
    };
    Kind kind;
    int line;
    Type type = Type::Void;      // VarDecl, or what For runs over
    bool constant = false;       // VarDecl written as INT!
    bool global = false;         // lives outside main: CUEs can see it
    bool shared = false;         // VarDecl written as SHARED
    bool step = false;           // Assign written as ++ or --
    ExprPtr start;               // For: the first number of a..b
    ExprPtr stride;              // For: the number after STEP, may be null
    std::string valueName;       // For: v in FOR (k, v IN dict)
    std::vector<ExprPtr> values;  // Case and Return: the values after the first
    struct Target { Type type; std::string name; bool constant; };
    std::vector<Target> targets;  // Unpack: the variables, in order
    std::string name;            // VarDecl, Assign, For
    std::string op;              // Assign: =, +=, ...
    ExprPtr expr;                // value, condition, limit, or subject (null: bare RETURN)
    std::string indexName;       // For: the variable after INDEX, may be empty
    ExprPtr target;              // Assign: set for name[i] = ..., name[i][j] = ...
    std::vector<ExprPtr> parts;  // Say: everything to print, in order
    Block body;                  // Switch: the Case statements
    Block elseBody;              // If: ELSE or nested If for ELIF, Switch: DEFAULT
};

struct Param {
    Type type;
    std::string name;
    ExprPtr value;  // the default, may be null
};

struct Task {
    std::string name;
    std::vector<Param> params;
    Type returnType = Type::Void;
    Block body;
    int line;
};

struct Program {
    std::set<std::string> loads;  // @LOAD <name>
    std::vector<std::shared_ptr<const EnumInfo>> enums;
    std::set<std::string> namespaces;
    std::vector<Task> tasks;
    Block statements;  // top-level code, run in order
};

std::string typeName(Type type);
Type typeFromName(const std::string& name);  // Void if unknown
void printProgram(const Program& program, std::ostream& out);