// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// What expressions.cpp, access.cpp and jsx.cpp share beside the members of Checker. No other part includes this file.
#pragma once

#include "script/internal/tsc/checker.hpp"

namespace script {
namespace internal {
namespace tsc {

/// In a namespace of their own because other parts may have functions of the same names. All are in expressions.cpp.
namespace exprs {

bool isErrorType(const Checker& c, const Type* type);
bool isTypeUsableAsPropertyName(const Type* type);
bool isArrayLikeType(Checker& c, Type* type);
bool isTupleLikeType(Checker& c, Type* type);
/// The function, module, file or property declaration whose flow a node is a part of.
Node* getControlFlowContainer(const Node* node);
/// "ignoreArrowFunctions": an arrow function in the initializer counts as a part of it.
bool isInPropertyInitializerOrClassStaticBlock(const Node* node, bool ignoreArrowFunctions);
/// A node of the checker's own, at the place of "range".
Node* makeNode(Checker& c, Kind kind, const Node* range, Node* parent);

}  // namespace exprs
}  // namespace tsc
}  // namespace internal
}  // namespace script
