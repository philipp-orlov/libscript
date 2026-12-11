// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The JavaScript that defines Lua's runtime and standard library (see prelude.cpp).
#pragma once

namespace script {
namespace internal {
namespace lua {

/// Run once per context, after the natives of `__lua` are installed; source name "<lua>".
const char* prelude() noexcept;

}  // namespace lua
}  // namespace internal
}  // namespace script
