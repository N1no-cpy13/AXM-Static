// src/ast.cpp  -  prints the tree, used to check the parser
#include "ast.hpp"

std::string typeName(Type type) {
    if (type.isTuple()) {
        std::string list;
        for (const Type& part : *type.parts) list += (list.empty() ? "(" : ", ") + typeName(part);
        return list + ")";
    }
    // same order as Type::Kind, up to Str
    static const char* names[] = {
        "VOID", "INT8", "INT16", "INT32", "INT",
        "UINT8", "UINT16", "UINT32", "UINT64",
        "FLOAT32", "FLOAT", "BOOL", "CHAR", "STR"};
    std::string name;
    if (type.isEnum())
        name = type.enumeration->name;
    else if (type.isList())
        name = "LIST(" + typeName(type.element()) + ")";
    else if (type.isDict())
        name = "DICT(" + typeName(type.keyType()) + ", " + typeName(type.element()) + ")";
    else
        name = names[type.kind];
    if (type.nullable) name += "?";
    return name;
}

Type typeFromName(const std::string& name) {
    if (name == "INT64") return Type::Int64;
    if (name == "FLOAT64") return Type::Float64;
    for (int i = 1; i <= Type::Str; ++i) {
        const Type type = static_cast<Type::Kind>(i);
        if (name == typeName(type)) return type;
    }
    return Type::Void;
}

namespace {

void printExpr(const Expr& e, std::ostream& out) {
    switch (e.kind) {
        case Expr::Kind::Char:
            out << '\'' << e.text << '\'';
            return;
        case Expr::Kind::Str:
            out << '"' << e.text << '"';
            return;
        case Expr::Kind::List:
        case Expr::Kind::Dict:
        case Expr::Kind::Text:
        case Expr::Kind::Index:
        case Expr::Kind::Method:
        case Expr::Kind::Unary:
        case Expr::Kind::Binary:
        case Expr::Kind::Call:
        case Expr::Kind::Is:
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
            out << "decl " << typeName(s.type) << (s.constant ? "! " : " ") << s.name << ' ';
            break;
        case Stmt::Kind::Assign:
            out << "assign " << s.name;
            out << ' ' << s.op << ' ';
            if (s.target) {
                printExpr(*s.target, out);
                out << ' ';
            }
            break;
        case Stmt::Kind::If: out << "if "; break;
        case Stmt::Kind::While: out << "while "; break;
        case Stmt::Kind::For:
            out << "for " << s.name;
            if (!s.indexName.empty()) out << " index " << s.indexName;
            out << " in ";
            break;
        case Stmt::Kind::Return: out << "return "; break;
        case Stmt::Kind::Break: out << "break"; break;
        case Stmt::Kind::Continue: out << "continue"; break;
        case Stmt::Kind::Say: out << "say "; break;
        case Stmt::Kind::Switch: out << "switch "; break;
        case Stmt::Kind::Case: out << "case "; break;
        case Stmt::Kind::Attempt: out << "attempt"; break;
        case Stmt::Kind::Expression: break;
        case Stmt::Kind::Unpack:
            out << "unpack ";
            for (const auto& target : s.targets)
                out << typeName(target.type) << (target.constant ? "! " : " ") << target.name << ' ';
            break;
    }
    if (s.expr) printExpr(*s.expr, out);
    for (const auto& value : s.values) {
        out << ' ';
        printExpr(*value, out);
    }
    for (const auto& part : s.parts) {
        out << ' ';
        printExpr(*part, out);
    }
    out << '\n';

    printBlock(s.body, depth + 1, out);
    if (!s.elseBody.empty()) {
        out << pad << (s.kind == Stmt::Kind::Switch ? "default\n"
                : s.kind == Stmt::Kind::Attempt ? "otherwise\n" : "else\n");
        printBlock(s.elseBody, depth + 1, out);
    }
}

void printBlock(const Block& block, int depth, std::ostream& out) {
    for (const auto& stmt : block) printStmt(*stmt, depth, out);
}

}  // namespace

void printProgram(const Program& program, std::ostream& out) {
    for (const Task& task : program.tasks) {
        out << "cue " << task.name << '(';
        for (size_t i = 0; i < task.params.size(); ++i) {
            if (i > 0) out << ", ";
            out << typeName(task.params[i].type) << ' ' << task.params[i].name;
        }
        out << ") -> " << typeName(task.returnType) << '\n';
        printBlock(task.body, 1, out);
    }
    printBlock(program.statements, 0, out);
}