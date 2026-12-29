// src/lexer.hpp
#pragma once
#include <stdexcept>
#include <string>
#include <vector>

#include "token.hpp"

struct CompileError : std::runtime_error {
	int line;
	CompileError(int line_, const std::string& message)
			: std::runtime_error(message), line(line_) {}
};

std::vector<Token> lex(const std::string& source);
