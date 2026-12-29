// src/codegen.hpp
#pragma once
#include <string>

#include "ast.hpp"

// Turns a checked program into an executable, or prints its LLVM IR.
// Throws std::runtime_error if LLVM or the linker fails.
void compile(const Program& program, const std::string& outputPath, bool emitLlvm);