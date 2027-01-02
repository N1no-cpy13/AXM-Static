// src/main.cpp
// Entry point of the AXM Static compiler.
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

#include "checker.hpp"
#include "codegen.hpp"
#include "lexer.hpp"
#include "parser.hpp"

namespace {

int usage() {
    std::cerr << "usage: axms <file.axms> [-o output] [--emit-llvm]\n";
    return 1;
}

}  // namespace

int main(int argc, char** argv) {
    std::string input, output;
    bool emitLlvm = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--emit-llvm") emitLlvm = true;
        else if (arg == "-o" && i + 1 < argc) output = argv[++i];
        else if (input.empty() && !arg.empty() && arg[0] != '-') input = arg;
        else return usage();
    }

    // the extension is required, so the output never overwrites the source
    const std::string extension = ".axms";
    if (input.size() <= extension.size() ||
        input.compare(input.size() - extension.size(), extension.size(), extension) != 0)
        return usage();
    if (output.empty()) output = input.substr(0, input.size() - extension.size());
    if (output.size() >= extension.size() &&
        output.compare(output.size() - extension.size(), extension.size(), extension) == 0) {
        std::cerr << "error: the output '" << output << "' would overwrite a source file\n";
        return 1;
    }

    std::ifstream file(input, std::ios::binary);
    if (!file) {
        std::cerr << "error: cannot open '" << input << "'\n";
        return 1;
    }
    std::ostringstream buffer;
    buffer << file.rdbuf();

    try {
        Program program = parse(lex(buffer.str()));
        check(program);
        compile(program, output, emitLlvm);
    } catch (const CompileError& error) {
        std::cerr << input << ":" << error.line << ": error: " << error.what() << "\n";
        return 1;
    } catch (const std::exception& error) {
        std::cerr << "error: " << error.what() << "\n";
        return 1;
    }
    return 0;
}