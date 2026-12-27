// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Baseline code made by a helper thread. Part of baseline_x64.cpp. The main thread reads what the templates take of the running
// program (`CodeLook`), a helper writes the code, and a later call or round of the function finds it (docs/vm-core.md).

CodeLook::Prop Baseline::propOf(VM& vm, CodeBlock* code, std::uint32_t i)
{
    using Prop = CodeLook::Prop;
    Prop p;
    p.at = i;
    const Ins& in = code->code[i];
    const std::uint16_t cacheId = code->code[i + 1].a;
    if (cacheId == kNoCache)
        return p;
    const InlineCache& ic = code->caches[cacheId];
    const auto auxOf = [&](std::uint32_t shape) {
        const Shape* const s = vm.shapeById(shape);
        return s && s->id == shape ? std::int32_t(s->aux) : -1;
    };
    if (in.opcode() == Op::InitProp) {
        p.kind = ic.shape == 0 || ic.next == 0 ? Prop::Shared : Prop::Add;
        p.next = ic.next;
        p.ways[0] = {ic.shape, ic.index, auxOf(ic.shape), nullptr, nullptr};
        return p;
    }
    const PolyCache* const pc = ic.pad && ic.pad <= code->poly.size() ? &code->poly[ic.pad - 1] : nullptr;
    if (ic.shape == 0 && pc && pc->n && (pc->e[0].kind == PolyEntry::OwnAccessor || pc->e[0].kind == PolyEntry::ProtoAccessor))
        return p;  // getters and setters are called from the general templates
    p.kind = Prop::Shared;
    const bool mega = ic.flags & InlineCache::kMegaSite;
    if (in.opcode() == Op::PutProp) {
        if (ic.shape == 0 || ic.holder || mega)
            return p;
        const std::int32_t aux = auxOf(ic.shape);
        if (ic.next != 0) {
            if (aux < 0 || auxOf(ic.next) < 0)
                return p;
            p.kind = Prop::Add;
            p.next = ic.next;
        } else {
            p.kind = Prop::Own;
        }
        p.ways[0] = {ic.shape, ic.index, aux, nullptr, ic.validity};
        return p;
    }
    if (ic.shape == 0 && code->atoms[in.c] == vm.atoms.length) {
        p.kind = Prop::Length;
        return p;
    }
    // (A method of a string or a number: the cache says where its prototype has it.)
    const bool known = ic.shape != 0 && ic.next == 0 && !mega && (!ic.holder || (ic.validity && ic.validity->valid)) &&
                       !(vm.protos.string && ic.shape == vm.protos.string->h.shape) &&
                       !(vm.protos.number && ic.shape == vm.protos.number->h.shape);
    if (known)
        p.ways[p.n++] = {ic.shape, ic.index, ic.holder ? std::int32_t(ic.holder->h.aux) : auxOf(ic.shape), ic.holder, ic.validity};
    if (!mega && pc)
        for (unsigned k = 0; k < pc->n; ++k) {
            const PolyEntry& e = pc->e[k];
            const bool own = e.kind == PolyEntry::OwnData;
            if (!own && !(e.kind == PolyEntry::ProtoData && e.holder && e.validity && e.validity->valid))
                continue;
            const std::int32_t aux = auxOf(e.shape);
            if (aux >= 0 && !(known && e.shape == ic.shape))
                p.ways[p.n++] = {e.shape, e.index, own ? aux : std::int32_t(e.holder->h.aux), own ? nullptr : e.holder, e.validity};
        }
    if (p.n)
        p.kind = Prop::Ways;
    return p;
}

void Baseline::wordsOf(VM& vm, CodeBlock* code, std::uint32_t i, std::vector<std::uint64_t>& to)
{
    const Ins& in = code->code[i];
    switch (in.opcode()) {
    case Op::GetGlobal: case Op::GetGlobalOrUndef: {
        const CodeBlock::GlobalRec rec = code->globalRecs[i];
        const std::uint32_t aux = vm.global->h.aux;
        to.push_back(rec.epoch == vm.globalEpoch && rec.index >= aux ? std::uint64_t(rec.index) << 32 | (rec.index - aux + 1) : 0);
        return;
    }
    case Op::PutGlobal:
        to.push_back(reinterpret_cast<std::uint64_t>(vm.global) | std::uint64_t(vm.global->h.aux) << 48);
        to.push_back(reinterpret_cast<std::uint64_t>(vm.globalWatch.get()));
        return;
    case Op::StrCat: to.push_back(vm.arraySiteOf(code, i)); return;
    case Op::NewObject: to.push_back(vm.rootShapeFor(vm.protos.object, std::uint8_t(in.b))->id); return;
    case Op::NewArray: {
        // The shape, and above it the place that a program's empty array learns its kind by.
        const std::uint64_t site = in.c == 1 && in.b <= JSArray::kSmall && vm.arrayKinds && !numberLiteralAt(*code, i) ? vm.arraySiteOf(code, i) : 0;
        to.push_back(site << 32 | vm.rootShapeFor(in.c == 2 ? vm.protos.arguments : vm.protos.array, 0)->id);
        return;
    }
    case Op::Closure: {
        // How many variables it has, its shape, the word of its flags and `rootId`, and where each variable is; 0: made by the runtime.
        const CodeBlock* const child = code->children[in.b];
        const std::uint32_t n = std::uint32_t(child->upvals.size());
        if (JSFunction::bytesFor(n) > 128 || JSFunction::outOfLine(n) || (child->flags & CodeBlock::kGenerator)) {
            to.push_back(0);
            return;
        }
        to.push_back(std::uint64_t(n) << 1 | 1);
        to.push_back(vm.rootShapeFor(vm.protos.function, 0)->id);
        to.push_back((JSFunction::kLazyProps | (child->constructor ? JSFunction::kConstructor : 0u) | vm.realmBits) |
                     std::uint64_t(child->rootId()) << 32);
        for (const UpvalDesc& d : child->upvals)
            to.push_back(d.index | std::uint64_t(bool(d.fromParentLocal)) << 32);
        return;
    }
    case Op::JNotCode: {
        // Whether the block is known, whether it takes any `this`, and its `rootId`.
        const JSValue want = code->consts[in.b];
        const CodeBlock* const callee =
            want.isInt32() ? vm.codeByUid(std::uint64_t(want.asInt32())) : static_cast<JSFunction*>(asObject(want))->code;
        const bool any = callee && (callee->flags & (CodeBlock::kStrict | CodeBlock::kArrow | CodeBlock::kNoThis));
        to.push_back(callee ? 1u | (any ? 2u : 0u) | std::uint64_t(callee->rootId()) << 32 : 0);
        return;
    }
    case Op::JNotPromise: to.push_back(vm.promiseCtor.bits); return;
    default: to.push_back(vm.builtinFor(in.b).bits); return;  // JNotBuiltin
    }
}

bool Baseline::lookAt(VM& vm, CodeBlock* code, std::uint32_t i, CodeLook& look)
{
    const Ins& in = code->code[i];
    switch (in.opcode()) {
    case Op::GetProp: case Op::PutProp: case Op::InitProp: {
        look.props.push_back(propOf(vm, code, i));
        const CodeLook::Prop& p = look.props.back();
        for (const CodeLook::Way& w : p.ways)
            if (w.validity && (w.holder || p.kind == CodeLook::Prop::Add)) {
                look.cells.push_back(w.validity);
                vm.retainValidity(w.validity);
            }
        return p.kind != CodeLook::Prop::General || in.opcode() == Op::InitProp;
    }
    case Op::GetGlobal: case Op::GetGlobalOrUndef: case Op::PutGlobal: case Op::StrCat: case Op::NewObject: case Op::NewArray:
    case Op::Closure: case Op::JNotCode: case Op::JNotPromise: case Op::JNotBuiltin: {
        const std::size_t at = look.words.size();
        look.words.push_back(i);
        look.words.push_back(0);
        wordsOf(vm, code, i, look.words);
        look.words[at + 1] = look.words.size() - at - 2;
        return true;
    }
    case Op::ModI: return std::int16_t(in.c) > 0;
    case Op::Nop: case Op::Mov: case Op::LoadK: case Op::LoadInt: case Op::LoadUndef: case Op::LoadNull: case Op::LoadTrue:
    case Op::LoadFalse: case Op::LoadHole: case Op::LoadUninit: case Op::Cache: case Op::Jmp: case Op::Ret:
    case Op::Call: case Op::CallSpread: case Op::New: case Op::GetElem: case Op::PutElem: case Op::TypeOf: case Op::InstanceOf:
    case Op::Not: case Op::JTrue: case Op::JFalse: case Op::Lt: case Op::Le: case Op::Gt: case Op::Ge: case Op::Eq: case Op::Ne:
    case Op::StrictEq: case Op::StrictNe: case Op::JLt: case Op::JLe: case Op::JGt: case Op::JGe: case Op::JNotLt: case Op::JNotLe:
    case Op::JNotGt: case Op::JNotGe: case Op::JStrictNe: case Op::JStrictEq: case Op::JEq: case Op::JNe: case Op::JLtI:
    case Op::JLeI: case Op::JGtI: case Op::JGeI: case Op::JNotLtI: case Op::JNotLeI: case Op::JNotGtI: case Op::JNotGeI:
    case Op::JStrictEqI: case Op::JStrictNeI: case Op::Add: case Op::Sub: case Op::Mul: case Op::Div: case Op::Mod:
    case Op::BitAnd: case Op::BitOr: case Op::BitXor: case Op::Shl: case Op::Shr: case Op::UShr: case Op::AddI: case Op::SubI:
    case Op::MulI: case Op::BitAndI: case Op::BitOrI: case Op::BitXorI: case Op::ShlI: case Op::ShrI: case Op::UShrI: case Op::Inc:
    case Op::Dec: case Op::Neg: case Op::BitNot: case Op::Exp: case Op::ToNumeric: case Op::ToString: case Op::ToConcat:
    case Op::GetUpval: case Op::PutUpval: case Op::GetBox: case Op::PutBox: case Op::NewBox: case Op::CheckInit: case Op::FnBox:
    case Op::NewThis: case Op::LoadCallee: case Op::Throw: case Op::In: case Op::Append: case Op::ArrayPush: case Op::Unshare:
    case Op::JNullish: case Op::JNotNullish: case Op::JUndefined: case Op::JNotUndefined: case Op::JHole: case Op::JNotCallee:
    case Op::IterNext: case Op::IterClose:
        return true;
    default:
        return false;
    }
}

/// A block's baseline code that a helper writes.
struct BaseJob
{
    CodeBlock* code;
    VM& vm;
    CodeLook look;
    Baseline::Written written;
    std::size_t limit = 0;       ///< `CodeLimit`
    bool wrote = false;
    unsigned aged = 0;           ///< collections since
    LeanVec<std::uint8_t> notes; ///< of a copy: its `Tier1Code::graphNotes` (`VM::copyNotes`)
    std::atomic<bool> done{false};

    BaseJob(VM& v, CodeBlock* c) : code(c), vm(v) {}
    ~BaseJob()
    {
        for (ValidityCell* v : look.cells)
            vm.releaseValidity(v);
    }

    static void run(void* job)
    {
        auto* const j = static_cast<BaseJob*>(job);
        try {
            const CodeLimit within(j->limit);
            j->wrote = Baseline::writeAll(j->vm, j->code, j->written, &j->look);
        } catch (...) {
            j->wrote = false;
        }
        j->done.store(true, std::memory_order_release);
    }

    /// The fewest instructions worth it: to give the work away and to come for it takes the time of some.
    static constexpr std::size_t kLeast = 24;
    /// The blocks the main thread compiles before the first is given away: to start the threads takes a program that runs for two
    /// milliseconds more than they save.
    static constexpr std::uint32_t kFirst = 32;
    /// Gives `code` to a helper when it is one for it.
    static void give(VM& vm, CodeBlock* code)
    {
        const std::size_t n = code->code.size();
        code->tries.noHelper = !vm.ctx.options.helperThreads || n < kLeast || vm.tier1Made < kFirst ||
                         (code->flags & (CodeBlock::kGenerator | CodeBlock::kPrivate | CodeBlock::kRestRegs)) || !Baseline::sitesReady(vm, code);
        if (code->tries.noHelper || !helperTakes())
            return;
        // What the templates name by its address, made now.
        Baseline::needCallTables(code);
        if (code->prof.empty())
            code->prof.assign(n + code->nparams + 2, 0);
        if (code->elemProf.empty())
            code->elemProf.assign(n, 0);
        if (code->elemKinds.empty())
            code->elemKinds.assign(n, 0);
        if (code->globalRecs.empty())
            code->globalRecs.assign(n, CodeBlock::GlobalRec{});
        if (code->callProf.empty())
            code->callProf.assign(n, 0);
        iterStubs();
        ropeStubs(vm);
        auto job = std::make_unique<BaseJob>(vm, code);
        CodeLook& look = job->look;
        for (std::uint32_t i = 0; i < n; i += i + 1 < n && code->code[i + 1].opcode() == Op::Cache ? 2 : 1)
            if (!Baseline::lookAt(vm, code, i, look) || ((code->prof[i] & kProfBig) && code->code[i].opcode() != Op::PutElem)) {
                code->tries.noHelper = true;
                return;
            }
        look.prof.assign(code->prof.begin(), code->prof.end());
        look.elemProf.assign(code->elemProf.begin(), code->elemProf.end());
        look.elemKinds.assign(code->elemKinds.begin(), code->elemKinds.end());
        job->limit = vm.ctx.options.jit.codeCacheLimit;
        vm.baseJobs.reserve(vm.baseJobs.size() + 1);
        if (giveHelper(&BaseJob::run, job.get(), true))
            vm.baseJobs.push_back(job.release());
    }

    /// Of a block the program wants code of: true when it has it now, or goes on without for now.
    static bool settles(VM& vm, CodeBlock* code, When when)
    {
        const auto at = std::find_if(vm.baseJobs.begin(), vm.baseJobs.end(), [&](const BaseJob* j) { return j->code == code; });
        if (at == vm.baseJobs.end()) {
            if (when == When::Near && fits(vm, code))
                give(vm, code);
            return when == When::Near;
        }
        BaseJob* const j = *at;
        if (!j->done.load(std::memory_order_acquire)) {
            if (when == When::Near)
                return true;
            if (takeBack(j)) {
                j->keepNotes();
                vm.baseJobs.erase(at);
                delete j;
                return false;
            }
            if (when == When::Due)
                return true;
            while (!j->done.load(std::memory_order_acquire))
                std::this_thread::yield();
        }
#if defined(__aarch64__)
        __asm__ volatile("isb" : : : "memory");  // (nothing fetched before the code was there)
#endif
        vm.baseJobs.erase(at);
        const std::unique_ptr<BaseJob> mine(j);
        if (!j->wrote) {
            j->keepNotes();
            return false;
        }
        j->written.validities.swap(j->look.cells);
        haveTier1(vm, code, Baseline::made(vm, code, j->written));
        if (!j->notes.empty())
            code->tier1->graphNotes = std::move(j->notes);
        return true;
    }
    /// The block's code is made here after all.
    void keepNotes()
    {
        if (notes.empty())
            return;
        vm.copyNotes.of = code->uid;
        vm.copyNotes.notes = std::move(notes);
    }
    static bool fits(VM& vm, CodeBlock* code)
    {
        const std::size_t limit = vm.ctx.options.jit.codeCacheLimit;
        return code->code.size() <= 20000 && entryStub() && !JSFunction::outOfLine(code->upvals.size()) && !(limit && codeInUse() > limit);
    }
};

bool writeCopy(VM& vm, CodeBlock* d)
{
    const std::size_t before = vm.baseJobs.size();
    if (vm.tier1Threshold < CodeBlock::kHelperFrom || !BaseJob::fits(vm, d))
        return false;
    BaseJob::give(vm, d);
    if (vm.baseJobs.size() == before)
        return false;
    if (vm.copyNotes.of == d->uid) {
        vm.baseJobs.back()->notes = std::move(vm.copyNotes.notes);
        vm.copyNotes = {};
    }
    return true;
}

bool copyWritten(VM& vm, CodeBlock* d, bool now)
{
    const bool given = std::any_of(vm.baseJobs.begin(), vm.baseJobs.end(), [&](const BaseJob* j) { return j->code == d; });
    if (given && !now) {
        const VM::CodeWork busy(vm);
        if (BaseJob::settles(vm, d, When::Near))
            return d->tier1 != nullptr;
    }
    compileTier1(vm, d);  // (what became of the job, it is wanted now)
    if (d->tier1 && vm.copyNotes.of == d->uid) {
        d->tier1->graphNotes = std::move(vm.copyNotes.notes);
        vm.copyNotes = {};
    }
    return true;
}

void dropBaseJobs(VM& vm, CodeBlock* code) noexcept
{
    for (std::size_t k = 0; k < vm.baseJobs.size();) {
        BaseJob* const j = vm.baseJobs[k];
        if (code && j->code != code) {
            ++k;
            continue;
        }
        if (!takeBack(j))
            while (!j->done.load(std::memory_order_acquire))
                std::this_thread::yield();
        if (j->wrote)
            releaseCode(j->written.span);
        delete j;
        vm.baseJobs.erase(vm.baseJobs.begin() + std::ptrdiff_t(k));
    }
}

/// After a full collection: what nothing has come back for goes.
void ageBaseJobs(VM& vm) noexcept
{
    for (std::size_t k = vm.baseJobs.size(); k-- > 0;)
        if (++vm.baseJobs[k]->aged > 3)
            dropBaseJobs(vm, vm.baseJobs[k]->code);
}
