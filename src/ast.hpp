// src/ast.hpp
#pragma once
#include <memory>
#include <ostream>
#include <string>
#include <vector>

// Void: a TASK without "->"
enum class Type { Void, Int, Float, Bool, Str };

struct Expr;
using ExprPtr = std::unique_ptr<Expr>;

struct Expr {
    enum class Kind { Int, Float, Str, Bool, Name, Unary, Binary, Call };
    Kind kind;
    std::string text;           // literal, name, operator, or called function
    std::vector<ExprPtr> args;  // operands or call arguments
    int line;
	Type type = Type::Void; // filled by the checker
};

struct Stmt;
using StmtPtr = std::unique_ptr<Stmt>;
using Block = std::vector<StmtPtr>;

struct Stmt {
    enum class Kind {
        VarDecl, Assign, If, While, For, Return, Break, Continue,
        Say, Sayf, Expression
    };
    Kind kind;
    int line;
    Type type = Type::Void;      // VarDecl
    std::string name;            // VarDecl, Assign, For
    std::string op;              // Assign: =, +=, ...
    ExprPtr expr;                // value, condition, or limit (null: bare RETURN)
    std::vector<ExprPtr> parts;  // Sayf: text and {expressions}
    Block body;
    Block elseBody;              // If: ELSE, or one nested If for ELIF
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
void printProgram(const Program& program, std::ostream& out);