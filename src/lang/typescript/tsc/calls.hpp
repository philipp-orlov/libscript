// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// What calls.cpp, functions.cpp and contextual.cpp share beside the members of Checker. No other part includes this file.
#pragma once

#include "script/internal/tsc/checker.hpp"

namespace script {
namespace internal {
namespace tsc {

/// In a namespace of their own because other parts may have functions of the same names. All are in contextual.cpp.
namespace calls {

bool isErrorType(Checker& c, Type* type);
bool isArrayLikeType(Checker& c, Type* type);
bool isMutableArrayLikeType(Checker& c, Type* type);
bool isTypeUsableAsPropertyName(Type* type);
/// What "await" gives for a promise; null when the type is none.
Type* getAwaitedTypeOfPromise(Checker& c, Type* type);

}  // namespace calls
}  // namespace tsc
}  // namespace internal
}  // namespace script
