// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Threads that help the thread of a context with work it waits for (a full collection). They belong to the process, are
// made at the first use, and sleep between uses.
#pragma once

namespace script {
namespace internal {

/// Runs `work(context, first)` on the caller (`first` true) and, at the same time, on up to `helpers` other threads; returns
/// when every one that started is done. How many start is not known: none, when the helpers work for another context, the
/// process may use one processor only, or no thread can be made. So `work` takes parts of a job from a counter until none is
/// left, and does not throw.
void runWithHelpers(unsigned helpers, void (*work)(void* context, bool first), void* context) noexcept;

/// Has a helper run `work` at some time after this, and does not wait for it. Asked again before it has started, it runs
/// once. False, and nothing will run, when there is no helper to be had. There is one such work for the process.
bool askHelper(void (*work)()) noexcept;

}  // namespace internal
}  // namespace script
