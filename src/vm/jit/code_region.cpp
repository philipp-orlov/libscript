// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "code_region.hpp"

#include "script/internal/helpers.hpp"

#include <algorithm>
#include <cstring>
#include <mutex>

#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))
#include <sys/mman.h>
#include <unistd.h>
#define SCRIPT_VM_CODE_REGION 1
#elif defined(_WIN32) && defined(__x86_64__)
#include <windows.h>
#define SCRIPT_VM_CODE_REGION 1
#elif defined(__APPLE__) && defined(__aarch64__)
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <sys/mman.h>
#define SCRIPT_VM_CODE_REGION 1
#endif

namespace script {
namespace internal {
namespace vm {
namespace jit {

#if defined(SCRIPT_VM_CODE_REGION)

namespace {

constexpr std::size_t kGranule = 64;
constexpr std::size_t kReservation = std::size_t(128) << 20;
/// Free ranges kept between pieces of code in use. A fixed table, made once with the region: freeing code never asks the
/// general allocator for memory. Past it, a freed range is counted as lost (`lost`) rather than remembered.
constexpr std::size_t kMaxHoles = 4096;
/// Code goes to addresses that have held none until the free ranges add up to this much, and into the free ranges after.
/// The branch predictor of a Cortex-X925 keeps what it learned of an address: code written over other code there had tens
/// of its branches mispredicted at every run, for as long as it ran (twice the time). Only where the pages of freed code
/// go back to the system (`releaseCode`).
#if !defined(_WIN32) && !defined(__APPLE__)
constexpr std::size_t kFresh = std::size_t(1) << 20;
#else
constexpr std::size_t kFresh = 0;
#endif

struct Hole
{
    std::size_t offset, bytes;
};

struct Region
{
    std::mutex lock;
    std::uint8_t* rw = nullptr;
    std::uint8_t* rx = nullptr;
    bool failed = false;
    std::size_t filled = 0;
    std::size_t used = 0;
    std::size_t holeBytes = 0;  ///< bytes in `holes`
    std::size_t lost = 0;       ///< bytes freed when `holes` was full: not used again
    std::size_t nholes = 0;
    std::size_t prepared = 0;  ///< pages before this have been touched, or a helper is at them (`prepareCode`)
    std::size_t wanted = 0;    ///< ... and are to be, before this
    Hole holes[kMaxHoles];  // by offset, never touching

    bool fresh() const noexcept { return holeBytes < kFresh && nholes < kMaxHoles / 2; }

    void eraseHole(std::size_t i) noexcept
    {
        std::memmove(holes + i, holes + i + 1, (nholes - i - 1) * sizeof(Hole));
        --nholes;
    }
#if defined(_WIN32)
    std::size_t committed = 0;  ///< bytes from the start that have memory behind them
#endif

    /// Memory behind the first `end` bytes. Windows commits a section's pages as they are wanted (64 KiB at a time);
    /// Linux gives a page at its first touch.
    bool commitTo(std::size_t end)
    {
#if defined(_WIN32)
        if (end <= committed)
            return true;
        const std::size_t want = (end + 0xFFFF) & ~std::size_t(0xFFFF);
        if (!VirtualAlloc(rw + committed, want - committed, MEM_COMMIT, PAGE_READWRITE))
            return false;
        committed = want;
#else
        (void)end;
#endif
        return true;
    }

    bool open()
    {
        if (rx)
            return true;
        if (failed)
            return false;
        failed = true;
#if defined(_WIN32)
        // One section with two views of it, as the memfd below: written through one, run through the other.
        const HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_EXECUTE_READWRITE | SEC_RESERVE,
                                                  DWORD(std::uint64_t(kReservation) >> 32), DWORD(kReservation), nullptr);
        if (!section)
            return false;
        void* w = MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, kReservation);
        void* x = w ? MapViewOfFile(section, FILE_MAP_READ | FILE_MAP_EXECUTE, 0, 0, kReservation) : nullptr;
        CloseHandle(section);  // the views keep it
        if (!w || !x) {
            if (w)
                UnmapViewOfFile(w);
            return false;
        }
        rw = static_cast<std::uint8_t*>(w);
        rx = static_cast<std::uint8_t*>(x);
        failed = false;
        return true;
#elif defined(__APPLE__)
        // One view with MAP_JIT: each thread sees it either written or run (pthread_jit_write_protect_np around each
        // write, in commitCode). The hardened runtime allows this with the entitlement com.apple.security.cs.allow-jit,
        // and kills a process that runs code of the two views below.
        void* both = mmap(nullptr, kReservation, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
        if (both != MAP_FAILED) {
            rw = rx = static_cast<std::uint8_t*>(both);
            failed = false;
            return true;
        }
        // Two views of the same pages, as the memfd below: the second view is a remap of the first. macOS refuses one
        // view that is written and run (without MAP_JIT), but not two views. The hardened runtime refuses this too.
        void* w = mmap(nullptr, kReservation, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (w == MAP_FAILED)
            return false;
        mach_vm_address_t x = 0;
        vm_prot_t cur, max;
        if (mach_vm_remap(mach_task_self(), &x, kReservation, 0, VM_FLAGS_ANYWHERE, mach_task_self(),
                          reinterpret_cast<mach_vm_address_t>(w), FALSE, &cur, &max, VM_INHERIT_NONE) != KERN_SUCCESS) {
            munmap(w, kReservation);
            return false;
        }
        if (mprotect(reinterpret_cast<void*>(x), kReservation, PROT_READ | PROT_EXEC) != 0) {
            munmap(reinterpret_cast<void*>(x), kReservation);
            munmap(w, kReservation);
            return false;
        }
        rw = static_cast<std::uint8_t*>(w);
        rx = reinterpret_cast<std::uint8_t*>(x);
        failed = false;
        return true;
#else
        int fd = -1;
#if defined(MFD_CLOEXEC)
        fd = memfd_create("script-vm-code", MFD_CLOEXEC);
#endif
        if (fd < 0)
            return false;
        if (ftruncate(fd, off_t(kReservation)) != 0) {
            close(fd);
            return false;
        }
        void* w = mmap(nullptr, kReservation, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        void* x = w == MAP_FAILED ? MAP_FAILED : mmap(nullptr, kReservation, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
        close(fd);
        if (w == MAP_FAILED || x == MAP_FAILED) {
            if (w != MAP_FAILED)
                munmap(w, kReservation);
            return false;
        }
        rw = static_cast<std::uint8_t*>(w);
        rx = static_cast<std::uint8_t*>(x);
        failed = false;
        return true;
#endif
    }
};

/// Never destroyed: a context that outlives static destruction (one held in a static of its own) still gives its code back.
Region& region()
{
    static Region* r = new Region;
    return *r;
}

}  // namespace

namespace {
thread_local bool refused = false;
}

bool codeRoomRefused() noexcept
{
    const bool was = refused;
    refused = false;
    return was;
}

CodeSpan allocateCode(std::size_t bytes) noexcept
{
    if (bytes == 0)
        return {};
    const std::size_t need = (bytes + kGranule - 1) & ~(kGranule - 1);
    Region& r = region();
    std::lock_guard<std::mutex> guard(r.lock);
    if (!r.open())
        return {};
    if (codeLimit && r.used + need > codeLimit) {
        refused = true;
        return {};
    }
    for (std::size_t i = r.fresh() ? r.nholes : 0; i < r.nholes; ++i) {
        Hole& h = r.holes[i];
        if (h.bytes < need)
            continue;
        const std::size_t at = h.offset;
        h.offset += need;
        h.bytes -= need;
        r.holeBytes -= need;
        if (h.bytes == 0)
            r.eraseHole(i);
        r.used += need;
        return {r.rw + at, r.rx + at, need};
    }
    if (r.filled + need > kReservation || !r.commitTo(r.filled + need)) {
        refused = true;
        return {};
    }
    const std::size_t at = r.filled;
    r.filled += need;
    r.used += need;
    return {r.rw + at, r.rx + at, need};
}

void releaseCode(const CodeSpan& span) noexcept
{
    if (!span)
        return;
    Region& r = region();
    std::lock_guard<std::mutex> guard(r.lock);
    const std::size_t offset = std::size_t(span.rx - r.rx);
    r.used -= span.bytes;
    Hole* const begin = r.holes;
    Hole* const end = r.holes + r.nholes;
    Hole* at = std::lower_bound(begin, end, offset, [](const Hole& h, std::size_t where) { return h.offset < where; });
    Hole joined{offset, span.bytes};
    std::size_t i = std::size_t(at - begin);
    if (i < r.nholes && r.holes[i].offset == offset + span.bytes) {
        joined.bytes += r.holes[i].bytes;
        r.holeBytes -= r.holes[i].bytes;
        r.eraseHole(i);
    }
    if (i > 0 && r.holes[i - 1].offset + r.holes[i - 1].bytes == offset) {
        --i;
        joined.offset = r.holes[i].offset;
        joined.bytes += r.holes[i].bytes;
        r.holeBytes -= r.holes[i].bytes;
        r.eraseHole(i);
    }
#if !defined(_WIN32) && !defined(__APPLE__)  // (Windows keeps the pages of a section's views committed: they are taken again from here; macOS has no MADV_REMOVE)
    // Give back to the system the pages the freed code touched that are now wholly free, inside the region as at its end:
    // they read as zero when taken again. (A page wholly free before was given back by the free that made it so.)
    const std::size_t page = std::size_t(sysconf(_SC_PAGESIZE));
    const std::size_t joinedEnd = joined.offset + joined.bytes;
    const std::size_t lo = std::max((joined.offset + page - 1) & ~(page - 1), offset & ~(page - 1));
    const std::size_t hi = joinedEnd == r.filled ? joinedEnd
                                                 : std::min(joinedEnd & ~(page - 1), (offset + span.bytes + page - 1) & ~(page - 1));
    if (hi > lo)
        madvise(r.rw + lo, hi - lo, MADV_REMOVE);
#endif
    if (joined.offset + joined.bytes == r.filled && !r.fresh()) {
        r.filled = joined.offset;
        return;
    }
    if (r.nholes == kMaxHoles) {
        r.lost += joined.bytes;  // the table of free ranges is full: this one is not used again
        return;
    }
    std::memmove(r.holes + i + 1, r.holes + i, (r.nholes - i) * sizeof(Hole));
    r.holes[i] = joined;
    ++r.nholes;
    r.holeBytes += joined.bytes;
}

#if defined(__linux__)
namespace {

/// A helper's part of `prepareCode`. (A kernel before 5.14 knows neither advice: the pages come at their first touch.)
void touchCodePages()
{
    constexpr int kPopulateRead = 22, kPopulateWrite = 23;
    Region& r = region();
    std::unique_lock<std::mutex> guard(r.lock);
    const std::size_t from = r.prepared, to = r.wanted;
    r.prepared = to;
    guard.unlock();
    if (from < to && madvise(r.rw + from, to - from, kPopulateWrite) == 0)
        madvise(r.rx + from, to - from, kPopulateRead);
}

}  // namespace

void prepareCode() noexcept
{
    constexpr std::size_t kLeast = std::size_t(64) << 10, kMost = std::size_t(512) << 10;
    Region& r = region();
    {
        std::lock_guard<std::mutex> guard(r.lock);
        // As much again as there is, so that a small program takes little.
        const std::size_t ahead = std::min(std::max(r.filled, kLeast), kMost);
        if (r.wanted >= r.filled + ahead / 2 || r.filled + ahead + kLeast > kReservation || !r.open())
            return;
        // (By 64 KiB: whole pages, whatever their size.)
        r.prepared = std::max(r.prepared, r.filled & ~(kLeast - 1));
        r.wanted = (r.filled + ahead + kLeast - 1) & ~(kLeast - 1);
    }
    askHelper(touchCodePages);
}
#else
void prepareCode() noexcept {}
#endif

void commitCode(const CodeSpan& span, const void* code, std::size_t bytes) noexcept
{
#if defined(__APPLE__)
    // (MAP_JIT: writable for this thread while it writes; code that runs on other threads is not touched.)
    pthread_jit_write_protect_np(0);
    std::memcpy(span.rw, code, bytes);
    pthread_jit_write_protect_np(1);
#else
    std::memcpy(span.rw, code, bytes);
#endif
#if defined(__APPLE__)
    // macOS does not let a program read CTR_EL0: the system's call does the work of the code below.
    sys_icache_invalidate(span.rx, bytes);
#elif defined(__aarch64__)
    // The data cache is written back through the view the bytes went in by, and the instruction cache forgets what it
    // had for the view they run from. CTR_EL0 says which of the two this processor needs (IDC, DIC) and the line sizes.
    std::uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    if (!(ctr & (std::uint64_t(1) << 28))) {
        const std::uintptr_t line = std::uintptr_t(4) << ((ctr >> 16) & 15);
        const std::uintptr_t end = reinterpret_cast<std::uintptr_t>(span.rw) + bytes;
        for (std::uintptr_t p = reinterpret_cast<std::uintptr_t>(span.rw) & ~(line - 1); p < end; p += line)
            __asm__ volatile("dc cvau, %0" : : "r"(p) : "memory");
        __asm__ volatile("dsb ish" : : : "memory");
    } else {
        __asm__ volatile("dsb ishst" : : : "memory");  // (the bytes are there for the fetches that follow)
    }
    if (!(ctr & (std::uint64_t(1) << 29))) {
        const std::uintptr_t line = std::uintptr_t(4) << (ctr & 15);
        const std::uintptr_t end = reinterpret_cast<std::uintptr_t>(span.rx) + bytes;
        for (std::uintptr_t p = reinterpret_cast<std::uintptr_t>(span.rx) & ~(line - 1); p < end; p += line)
            __asm__ volatile("ic ivau, %0" : : "r"(p) : "memory");
        __asm__ volatile("dsb ish" : : : "memory");
    }
    __asm__ volatile("isb" : : : "memory");
#endif
}

void patchCode(std::uint8_t* rx, std::uint32_t word) noexcept
{
    Region& r = region();
    commitCode(CodeSpan{r.rw + (rx - r.rx), rx, 4}, &word, 4);
}

void patchJump(std::uint8_t* at, const std::uint8_t* to) noexcept
{
#if defined(__aarch64__)
    patchCode(at, 0x14000000u | ((std::uint32_t(std::int32_t(to - at) >> 2)) & 0x03FFFFFFu));
#else
    // jmp rel32 over the five bytes of nop, in one store of the aligned word that holds them: code running elsewhere sees
    // the nop or the jump, never part of either.
    Region& r = region();
    const auto word = reinterpret_cast<std::uintptr_t>(at) & ~std::uintptr_t(7);
    const std::size_t off = reinterpret_cast<std::uintptr_t>(at) - word;
    auto* rw = reinterpret_cast<std::uint64_t*>(r.rw + (reinterpret_cast<std::uint8_t*>(word) - r.rx));
    std::uint8_t bytes[8];
    std::memcpy(bytes, rw, 8);
    const std::int32_t rel = std::int32_t(to - (at + 5));
    bytes[off] = 0xE9;
    std::memcpy(bytes + off + 1, &rel, 4);
    std::uint64_t value;
    std::memcpy(&value, bytes, 8);
    __atomic_store_n(rw, value, __ATOMIC_RELEASE);
#endif
}

std::size_t codeInUse() noexcept
{
    Region& r = region();
    std::lock_guard<std::mutex> guard(r.lock);
    return r.used;
}

CodeRegionStats codeRegionStats() noexcept
{
    Region& r = region();
    std::lock_guard<std::mutex> guard(r.lock);
    return CodeRegionStats{r.used, r.holeBytes, r.lost, r.filled};
}

#else

bool codeRoomRefused() noexcept { return false; }
CodeSpan allocateCode(std::size_t) noexcept { return {}; }
void releaseCode(const CodeSpan&) noexcept {}
void prepareCode() noexcept {}
void commitCode(const CodeSpan&, const void*, std::size_t) noexcept {}
void patchCode(std::uint8_t*, std::uint32_t) noexcept {}
void patchJump(std::uint8_t*, const std::uint8_t*) noexcept {}
std::size_t codeInUse() noexcept { return 0; }
CodeRegionStats codeRegionStats() noexcept { return {}; }

#endif

}  // namespace jit
}  // namespace vm
}  // namespace internal
}  // namespace script
