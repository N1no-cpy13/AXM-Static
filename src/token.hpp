// src/token.hpp
#pragma once
#include <string>

enum class TokenKind {
    // literals and names
    Identifier, IntLiteral, FloatLiteral, CharLiteral, StringLiteral,
    // keywords
    KwCue, KwReturn, KwIf, KwElif, KwElse, KwWhile, KwFor, KwIn,
    KwBreak, KwContinue, KwSay, KwAnd, KwOr, KwNot,
    KwTrue, KwFalse, TypeName, KwVoid,
    KwSwitch, KwCase, KwDefault, KwList, KwNull, KwDict, KwIndex, KwAttempt, KwOtherwise, KwEnum, KwLoad, KwShared, KwNamespace, KwIs,
    // operators and punctuation
    Plus, Minus, Star, Slash, Percent, StarStar, QuestionQuestion,
    Amp, Pipe, Caret, Tilde, ShiftLeft, ShiftRight,
    Assign, PlusAssign, MinusAssign, StarAssign, SlashAssign, PercentAssign,
    AmpAssign, PipeAssign, CaretAssign, ShiftLeftAssign, ShiftRightAssign,
    Equal, NotEqual, Less, Greater, LessEqual, GreaterEqual,
    Arrow, Bang, LParen, RParen, LBrace, RBrace, Comma, Semicolon,
    LBracket, RBracket, Dot, Question, Colon,
    PlusPlus, MinusMinus, DotDot,
    EndOfFile
};

struct Token {
    TokenKind kind;
    std::string text;  // name, number, or decoded string content
    int line;
};

const char* tokenName(TokenKind kind);