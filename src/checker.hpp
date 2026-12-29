// src/checker.hpp
#pragma once
#include "ast.hpp"

// Checks all rules and fills Expr::type. Throws CompileError.
void check(Program& program);