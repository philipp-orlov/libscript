// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "script/internal/helpers.hpp"
#include "script/internal/common.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>

#include "sys/proc.hpp"

#if !defined(_WIN32)
#include <pthread.h>
#include <signal.h>
#if defined(__linux__)
#include <sched.h>
#endif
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
    std::atomic<unsigned> threads{0};
    void (*work)(void*, bool) = nullptr;
    void* context = nullptr;
    void (*asked)() = nullptr;  ///< `askHelper`: not started yet
    std::deque<std::pair<void (*)(void*), void*>> given;  ///< `giveHelper`: not started yet
    std::deque<std::pair<void (*)(void*), void*>> soon;   ///< the same, before those
    std::atomic<unsigned> soonWaits{0};                   ///< how many there are of those
    unsigned atGiven = 0;                                 ///< helpers at one of those
};

/// One round of a short wait.
inline void relax() noexcept
{
#if defined(__aarch64__)
    __asm__ volatile("isb");
#elif defined(__x86_64__)
    __builtin_ia32_pause();
#endif
}

void helper(Pool& p) noexcept
{
    std::unique_lock<std::mutex> lock(p.mutex);
    bool dirty = false;  // work has run since this thread last gave its cached blocks back
    std::uint64_t turn = 0;
    for (std::uint64_t seen = 0;;) {
        const auto ready = [&] { return (p.places && p.job != seen) || p.asked || !p.given.empty() || !p.soon.empty(); };
        if (dirty && !ready()) {
            // Before it sleeps: what it keeps for itself would lie there.
            dirty = false;
            lock.unlock();
            payload_cache::flushThisThread();
            lock.lock();
        }
        p.wake.wait(lock, ready);
        dirty = true;
        if ((!p.places || p.job == seen) && !p.asked) {
            // Alternate `p.soon` and `p.given` when both are non-empty so baseline pre-compiles cannot starve Graph-tier jobs.
            const bool soon = !p.soon.empty() && (p.given.empty() || (++turn & 1));
            auto& from = soon ? p.soon : p.given;
            const auto [work, context] = from.front();
            from.pop_front();
            p.soonWaits.store(unsigned(p.soon.size()), std::memory_order_relaxed);
            ++p.atGiven;
            lock.unlock();
            work(context);
            if (soon) {
                // (The next is given at once, often: to wake a thread takes longer than such a work.)
                const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(50);
                while (!p.soonWaits.load(std::memory_order_relaxed) && std::chrono::steady_clock::now() < until)
                    relax();
            }
            lock.lock();
            --p.atGiven;
            continue;
        }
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
    sigfillset(&all); // (a macro on macOS)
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
    static const unsigned n = [] {
#if defined(__linux__)
        // (`hardware_concurrency` counts the processors of the machine, whatever `taskset` or a container left to the process.)
        cpu_set_t mine;
        if (::sched_getaffinity(0, sizeof mine, &mine) == 0)
            return unsigned(CPU_COUNT(&mine));
#endif
        return std::thread::hardware_concurrency();
    }();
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
        if (!p.threads.load(std::memory_order_relaxed) && startHelper(p))
            p.threads.fetch_add(1, std::memory_order_relaxed);
        if (!p.threads.load(std::memory_order_relaxed))
            return false;
        p.asked = work;
    }
    p.wake.notify_one();
    return true;
}

/// The most helpers at what `giveHelper` was given: two (a full collection wants the others), and one for what is wanted soon.
static unsigned mostGiven(bool soon) noexcept
{
    return std::min(most(), soon ? 3u : 2u);
}

/// How many works may wait for `giveHelper`'s `soon`.
static constexpr std::size_t kMostSoon = 16;

/// When the program of the process began (`programBegins`; 0: not yet), and how long after that the first thread is worth it.
static std::atomic<std::uint64_t> began{0};
static constexpr std::uint64_t kStartNs = 500000;

void programBegins(bool again) noexcept
{
    std::uint64_t none = 0;
    if (!began.compare_exchange_strong(none, sys::monotonicNs(), std::memory_order_relaxed) && again)
        began.store(sys::monotonicNs(), std::memory_order_relaxed);
}

bool helperTakes() noexcept
{
    if (!most())
        return false;
    Pool& p = pool();
    if (!p.threads.load(std::memory_order_relaxed) && sys::monotonicNs() - began.load(std::memory_order_relaxed) < kStartNs)
        return false;
    return p.soonWaits.load(std::memory_order_relaxed) < kMostSoon;
}

bool giveHelper(void (*work)(void* context), void* context, bool soon) noexcept
{
    const unsigned at = mostGiven(soon);
    if (!at)
        return false;
    Pool& p = pool();
    {
        std::lock_guard<std::mutex> lock(p.mutex);
        if (soon && p.soon.size() >= kMostSoon)
            return false;
        unsigned live = p.threads.load(std::memory_order_relaxed);
        while (live < at && live <= p.given.size() + p.soon.size() + p.atGiven && startHelper(p))
            live = p.threads.fetch_add(1, std::memory_order_relaxed) + 1;
        if (!live)
            return false;
        try {
            (soon ? p.soon : p.given).emplace_back(work, context);
            p.soonWaits.store(unsigned(p.soon.size()), std::memory_order_relaxed);
        } catch (...) {
            return false;
        }
    }
    p.wake.notify_one();
    return true;
}

bool takeBack(void* context, bool idle) noexcept
{
    Pool& p = pool();
    std::lock_guard<std::mutex> lock(p.mutex);
    if (idle && p.atGiven)
        return false;
    for (auto* const of : {&p.given, &p.soon})
        for (auto it = of->begin(); it != of->end(); ++it)
            if (it->second == context) {
                of->erase(it);
                p.soonWaits.store(unsigned(p.soon.size()), std::memory_order_relaxed);
                return true;
            }
    return false;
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
        unsigned live = p.threads.load(std::memory_order_relaxed);
        while (live < helpers && startHelper(p))
            live = p.threads.fetch_add(1, std::memory_order_relaxed) + 1;
        p.work = work;
        p.context = context;
        p.places = helpers < live ? helpers : live;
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
