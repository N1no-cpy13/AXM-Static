// src/ast.cpp  -  prints the tree, used to check the parser
#include "ast.hpp"

const char* typeName(Type type) {
    switch (type) {
        case Type::Int: return "INT";
        case Type::Float: return "FLOAT";
        case Type::Bool: return "BOOL";
        case Type::Str: return "STR";
        case Type::Void: break;
    }
    return "VOID";
}

namespace {

void printExpr(const Expr& e, std::ostream& out) {
    switch (e.kind) {
        case Expr::Kind::Str:
            out << '"' << e.text << '"';
            return;
        case Expr::Kind::Unary:
        case Expr::Kind::Binary:
        case Expr::Kind::Call:
            out << '(' << e.text;
            for (const auto& arg : e.args) {
                out << ' ';
                printExpr(*arg, out);
            }
            out << ')';
            return;
        default:
            out << e.text;
    }
}

void printBlock(const Block& block, int depth, std::ostream& out);

void printStmt(const Stmt& s, int depth, std::ostream& out) {
    const std::string pad(depth * 2, ' ');
    out << pad;
    switch (s.kind) {
        case Stmt::Kind::VarDecl:
            out << "decl " << typeName(s.type) << ' ' << s.name << ' ';
            break;
        case Stmt::Kind::Assign:
            out << "assign " << s.name << ' ' << s.op << ' ';
            break;
        case Stmt::Kind::If: out << "if "; break;
        case Stmt::Kind::While: out << "while "; break;
        case Stmt::Kind::For: out << "for " << s.name << " in "; break;
        case Stmt::Kind::Return: out << "return "; break;
        case Stmt::Kind::Break: out << "break"; break;
        case Stmt::Kind::Continue: out << "continue"; break;
        case Stmt::Kind::Say: out << "say "; break;
        case Stmt::Kind::Sayf: out << "sayf"; break;
        case Stmt::Kind::Expression: break;
    }
    if (s.expr) printExpr(*s.expr, out);
    for (const auto& part : s.parts) {
        out << ' ';
        printExpr(*part, out);
    }
    out << '\n';

    printBlock(s.body, depth + 1, out);
    if (!s.elseBody.empty()) {
        out << pad << "else\n";
        printBlock(s.elseBody, depth + 1, out);
    }
}

void printBlock(const Block& block, int depth, std::ostream& out) {
    for (const auto& stmt : block) printStmt(*stmt, depth, out);
}

}  // namespace

void printProgram(const Program& program, std::ostream& out) {
    for (const Task& task : program.tasks) {
        out << "task " << task.name << '(';
        for (size_t i = 0; i < task.params.size(); ++i) {
            if (i > 0) out << ", ";
            out << typeName(task.params[i].type) << ' ' << task.params[i].name;
        }
        out << ") -> " << typeName(task.returnType) << '\n';
        printBlock(task.body, 1, out);
    }
    printBlock(program.statements, 0, out);
}