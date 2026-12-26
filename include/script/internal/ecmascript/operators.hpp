// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// What the parser and the parser without a tree both ask of a token.
#pragma once

#include "script/internal/ecmascript/lexer.hpp"

namespace script {
namespace internal {
namespace ecmascript {

/// Binding power of a binary operator, or 0 when it is not one.
inline int precedenceOf(Tok t) noexcept
{
    switch (t) {
        case Tok::QuestionQuestion: return 1;
        case Tok::OrOr: return 2;
        case Tok::AndAnd: return 3;
        case Tok::Pipe: return 4;
        case Tok::Caret: return 5;
        case Tok::Amp: return 6;
        case Tok::EqEq:
        case Tok::NotEq:
        case Tok::EqEqEq:
        case Tok::NotEqEq: return 7;
        case Tok::Lt:
        case Tok::Gt:
        case Tok::Le:
        case Tok::Ge:
        case Tok::In:
        case Tok::InstanceOf: return 8;
        case Tok::Shl:
        case Tok::Shr:
        case Tok::UShr: return 9;
        case Tok::Plus:
        case Tok::Minus: return 10;
        case Tok::Star:
        case Tok::Slash:
        case Tok::Percent: return 11;
        case Tok::StarStar: return 12;
        default: return 0;
    }
}

inline bool isAssignOp(Tok t) noexcept
{
    switch (t) {
        case Tok::Assign:
        case Tok::PlusAssign:
        case Tok::MinusAssign:
        case Tok::StarAssign:
        case Tok::SlashAssign:
        case Tok::PercentAssign:
        case Tok::StarStarAssign:
        case Tok::ShlAssign:
        case Tok::ShrAssign:
        case Tok::UShrAssign:
        case Tok::AmpAssign:
        case Tok::PipeAssign:
        case Tok::CaretAssign:
        case Tok::AndAssign:
        case Tok::OrAssign:
        case Tok::NullishAssign: return true;
        default: return false;
    }
}

/// Clears a parser flag for the lifetime of a nested construct and puts it
/// back afterwards. Used to let `in` mean the operator again inside brackets
/// while a `for (... in ...)` head is being parsed.
struct FlagReset
{
    bool& flag;
    bool saved;
    explicit FlagReset(bool& f) noexcept : flag(f), saved(f) { flag = false; }
    ~FlagReset() { flag = saved; }
};

}  // namespace ecmascript
}  // namespace internal
}  // namespace script
