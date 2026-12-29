// src/token.hpp
#pragma once
#include <string>

enum class TokenKind {
    // literals and names
    Identifier, IntLiteral, FloatLiteral, StringLiteral,
    // keywords
    KwTask, KwReturn, KwIf, KwElif, KwElse, KwWhile, KwDo, KwFor, KwIn,
    KwBreak, KwContinue, KwSay, KwSayf, KwAnd, KwOr, KwNot,
    KwTrue, KwFalse, KwInt, KwFloat, KwBool, KwStr,
    // operators and punctuation
    Plus, Minus, Star, Slash, Percent,
    Assign, PlusAssign, MinusAssign, StarAssign, SlashAssign, PercentAssign,
    Equal, NotEqual, Less, Greater, LessEqual, GreaterEqual,
    Arrow, LParen, RParen, Comma,
    // layout
    Newline, Indent, Dedent, EndOfFile
};

struct Token {
    TokenKind kind;
    std::string text;  // name, number, or decoded string content
    int line;
};

const char* tokenName(TokenKind kind);