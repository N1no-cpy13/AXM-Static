// src/parser.hpp
#pragma once
#include <vector>

#include "ast.hpp"
#include "token.hpp"

Program parse(const std::vector<Token>& tokens);