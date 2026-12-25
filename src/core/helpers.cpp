// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "script/internal/helpers.hpp"

#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

#if !defined(_WIN32)
#include <pthread.h>
#include <signal.h>
#endif

namespace script {
namespace internal {

namespace {

struct Pool
{
    std::mutex inUse;  ///< held by the thread that is helped
    std::mutex mutex;  ///< guards the rest
    std::condition_variable wake, done;
    std::uint64_t job = 0;  ///< one more for each `runWithHelpers`
    unsigned places = 0;    ///< helpers that may still start on the job
    unsigned running = 0;
    unsigned threads = 0;
    void (*work)(void*, bool) = nullptr;
    void* context = nullptr;
    void (*asked)() = nullptr;  ///< `askHelper`: not started yet
};

void helper(Pool& p) noexcept
{
    std::unique_lock<std::mutex> lock(p.mutex);
    for (std::uint64_t seen = 0;;) {
        p.wake.wait(lock, [&] { return (p.places && p.job != seen) || p.asked; });
        if (!p.places || p.job == seen) {
            auto* const asked = p.asked;
            p.asked = nullptr;
            lock.unlock();
            asked();
            lock.lock();
            continue;
        }
        seen = p.job;
        --p.places;
        ++p.running;
        auto* const work = p.work;
        void* const context = p.context;
        lock.unlock();
        work(context, false);
        lock.lock();
        if (--p.running == 0)
            p.done.notify_one();
    }
}

/// A helper takes no signal: the host's handlers run on the host's threads.
bool startHelper(Pool& p) noexcept
{
#if !defined(_WIN32)
    sigset_t all, old;
    ::sigfillset(&all);
    ::pthread_sigmask(SIG_BLOCK, &all, &old);
#endif
    bool started = true;
    try {
        std::thread([&p] { helper(p); }).detach();
    } catch (...) {
        started = false;
    }
#if !defined(_WIN32)
    ::pthread_sigmask(SIG_SETMASK, &old, nullptr);
#endif
    return started;
}

/// Never destroyed: the threads sleep in it when the process ends.
Pool& pool()
{
    static Pool& p = *new Pool;
    return p;
}

/// As many helpers as may run next to the caller on the processors this process may use.
unsigned most() noexcept
{
    static const unsigned n = std::thread::hardware_concurrency();
    return n > 1 ? n - 1 : 0;
}

}  // namespace

bool askHelper(void (*work)()) noexcept
{
    if (!most())
        return false;
    Pool& p = pool();
    {
        std::lock_guard<std::mutex> lock(p.mutex);
        if (!p.threads && startHelper(p))
            ++p.threads;
        if (!p.threads)
            return false;
        p.asked = work;
    }
    p.wake.notify_one();
    return true;
}

void runWithHelpers(unsigned helpers, void (*work)(void* context, bool first), void* context) noexcept
{
    Pool& p = pool();
    helpers = helpers < most() ? helpers : most();
    std::unique_lock<std::mutex> mine(p.inUse, std::defer_lock);
    if (!helpers || !mine.try_lock()) {
        work(context, true);
        return;
    }
    {
        std::lock_guard<std::mutex> lock(p.mutex);
        while (p.threads < helpers && startHelper(p))
            ++p.threads;
        p.work = work;
        p.context = context;
        p.places = helpers < p.threads ? helpers : p.threads;
        ++p.job;
    }
    p.wake.notify_all();
    work(context, true);
    std::unique_lock<std::mutex> lock(p.mutex);
    p.places = 0;  // one that has not started finds nothing left to do
    p.done.wait(lock, [&] { return p.running == 0; });
}

}  // namespace internal
}  // namespace script
