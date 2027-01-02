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
    const auto auxOf = [&](std::uint32_t shape) {
        const Shape* const s = vm.shapeById(shape);
        return s && s->id == shape ? std::int32_t(s->aux) : -1;
    };
    const auto wayOf = [&](const PolyEntry& e, bool own) {
        return CodeLook::Way{e.shape, e.index, own ? auxOf(e.shape) : std::int32_t(e.holder->h.aux), own ? nullptr : e.holder, e.validity};
    };
    if (in.opcode() == Op::JNotGetter || in.opcode() == Op::JNotSetter) {
        for (std::uint32_t k = 0; k < std::size(PolyCache{}.e); ++k)
            if (const PolyEntry* const e = getterEntry(vm, code, i, k))
                p.ways[p.n++] = wayOf(*e, e->kind == PolyEntry::OwnAccessor);
        return p;
    }
    const std::uint16_t cacheId = code->code[i + 1].a;
    if (cacheId == kNoCache)
        return p;
    const InlineCache& ic = code->caches[cacheId];
    if (in.opcode() == Op::InitProp) {
        p.kind = ic.shape == 0 || ic.next == 0 ? Prop::Shared : Prop::Add;
        p.next = ic.next;
        p.ways[0] = {ic.shape, ic.index, auxOf(ic.shape), nullptr, nullptr};
        return p;
    }
    const PolyCache* const pc = ic.pad && ic.pad <= code->poly.size() ? &code->poly[ic.pad - 1] : nullptr;
    p.kind = Prop::Shared;
    const bool mega = ic.flags & InlineCache::kMegaSite;
    if (ic.shape == 0 && pc && (in.opcode() == Op::PutProp || code->atoms[in.c] != vm.atoms.length) &&
        std::all_of(pc->e, pc->e + pc->n, [](const PolyEntry& e) { return e.kind == PolyEntry::OwnAccessor || e.kind == PolyEntry::ProtoAccessor; })) {
        for (unsigned k = 0; k < pc->n; ++k)
            if (const PolyEntry& e = pc->e[k]; e.kind == PolyEntry::OwnAccessor || (e.holder && e.validity && e.validity->valid))
                p.ways[p.n++] = wayOf(e, e.kind == PolyEntry::OwnAccessor);
        if (p.n) {
            p.kind = Prop::Accessor;
            p.mega = mega;
            return p;
        }
    }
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
        const CodeBlock::GlobalRec rec = *code->globalRecAt(i);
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
        // The shape, and above it the place that a program's array learns its kind and its room by; the room.
        const std::uint32_t places = VM::literalPlaces(in, i < code->elemProf.size() ? code->elemProf[i] : std::uint16_t(0));
        const std::uint64_t site = in.c != 2 && (places < JSArray::kSmall || (in.c && places == JSArray::kSmall && vm.arrayKinds)) ? vm.arraySiteOf(code, i) : 0;
        to.push_back(places);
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
    case Op::PromiseNew: {
        void *shared0 = nullptr, *shared1 = nullptr;
        const std::uint32_t s0 = (in.b & 1u) ? bi::resolverCellImage(vm, 0, &shared0) : 0;
        const std::uint32_t s1 = (in.b & 2u) ? bi::resolverCellImage(vm, 1, &shared1) : 0;
        to.insert(to.end(), {bi::promiseCellShape(vm), s0, reinterpret_cast<std::uint64_t>(shared0),
                             s1, reinterpret_cast<std::uint64_t>(shared1), vm.realmBits});
        return;
    }
    case Op::NewRegExp: {
        // Where the site's literal is kept (0: the runtime makes one each time), and the function that takes it.
        const JSValue pattern = code->consts[in.b], flags = code->consts[in.c];
        if (!vm.shareMatchLiterals || !regExpArgument(&in) || asString(flags)->text().find(u'y') != StringView::npos) {
            to.insert(to.end(), {0, 0});
            return;
        }
        // (Which of them it is goes by the name it was read by, a little before; the callee is compared.)
        JSValue taker = vm.regexpTakers[0];
        for (std::uint32_t j = i; j-- > 0 && i - j < 16;)
            if (const Ins& read = code->code[j]; read.opcode() == Op::GetProp && read.a == in.a - 2u) {
                const JSValue* const named = vm.protos.string->findOwn(vm, code->atoms[read.c]);
                for (const JSValue v : vm.regexpTakers)
                    if (named && v == *named)
                        taker = v;
                break;
            }
        to.insert(to.end(), {reinterpret_cast<std::uint64_t>(&vm.regexpLiteral(pattern, flags)), taker.bits});
        return;
    }
    case Op::SharedRegExp:
        to.insert(to.end(), {reinterpret_cast<std::uint64_t>(&vm.regexpLiteral(code->consts[in.b], code->consts[in.c])), 0});
        return;
    case Op::IterInit: {
        // The root shape of arrays (0: arrays do not iterate as made); then of `Array.prototype` and of its iterators'
        // prototype the validity, where the method is, and the method.
        std::uint8_t attrs = 0;
        JSObject* const arrays = vm.protos.array;
        JSObject* const iterators = vm.protos.iteratorFamilies[bi::kArrayIterator];
        const JSValue* const iter = arrays->findOwn(vm, vm.atoms.symIterator, &attrs);
        const JSValue* const next = iterators->findOwn(vm, vm.atoms.next, &attrs);
        ValidityCell* const ofArray = vm.validityOf(arrays);
        ValidityCell* const ofNext = vm.validityOf(iterators);
        if (!iter || !next || *iter != vm.origArrayValues || *next != vm.origIteratorNext || !ofArray->valid || !ofNext->valid ||
            hasReturn(vm, iterators)) {
            to.push_back(0);
            return;
        }
        to.insert(to.end(), {realmOf(vm).arrayRoot, reinterpret_cast<std::uint64_t>(ofArray), reinterpret_cast<std::uint64_t>(iter),
                             vm.origArrayValues.bits, reinterpret_cast<std::uint64_t>(ofNext), reinterpret_cast<std::uint64_t>(next),
                             vm.origIteratorNext.bits});
        return;
    }
    case Op::GenNew: {
        // The size of the generator's cell (0: made by the runtime), where its function keeps the shape, its class, and the
        // words of its state.
        const auto key = std::uint64_t(code->consts[in.c].asNumber());
        CodeBlock* const of = vm.codeByUid(key / 4096);
        if (!of || !generatorInCell(of) || in.b != 2u + of->suspendMax) {
            to.push_back(0);
            return;
        }
        std::uint64_t words[kGenStateWords];
        generatorImage(of, of->suspendMax, std::uint32_t(key % 4096), words);
        to.insert(to.end(), {generatorCellBytes(of), reinterpret_cast<std::uint64_t>(&of->generatorShape),
                             std::uint64_t((of->flags & CodeBlock::kAsyncGen) ? ObjClass::AsyncGenerator : ObjClass::Generator)});
        to.insert(to.end(), words, words + kGenStateWords);
        return;
    }
    default: to.push_back(vm.builtinFor(in.b).bits); return;  // JNotBuiltin
    }
}

CodeLook::Realm Baseline::realmOf(VM& vm)
{
    if (!vm.arrayRootShape)
        vm.arrayRootShape = vm.rootShapeFor(vm.protos.array, 0)->id;
    if (!vm.argumentsRootShape)
        vm.argumentsRootShape = vm.rootShapeFor(vm.protos.arguments, 0)->id;
    return {vm.realmBits, vm.arrayRootShape, vm.argumentsRootShape, vm.origGeneratorNext.bits, vm.origAsyncGenNext.bits};
}

bool Baseline::stillSo(VM& vm, CodeBlock* code, const CodeLook& look)
{
    if (!(look.realm == realmOf(vm)))
        return false;
    std::vector<std::uint64_t> now;
    for (std::size_t at = 0; at < look.words.size(); at += 2 + look.words[at + 1]) {
        const std::uint32_t i = std::uint32_t(look.words[at]);
        if (const Op op = code->code[i].opcode(); op == Op::GetGlobal || op == Op::GetGlobalOrUndef)
            continue;  // (the code compares the record, which has often learned meanwhile)
        now.clear();
        wordsOf(vm, code, i, now);
        if (!std::equal(now.begin(), now.end(), look.words.begin() + std::ptrdiff_t(at) + 2, look.words.begin() + std::ptrdiff_t(at + 2 + look.words[at + 1])))
            return false;
    }
    return true;
}

bool Baseline::lookAt(VM& vm, CodeBlock* code, std::uint32_t i, CodeLook& look)
{
    const Ins& in = code->code[i];
    switch (in.opcode()) {
    case Op::GetProp: case Op::PutProp: case Op::InitProp: case Op::JNotGetter: case Op::JNotSetter: {
        look.props.push_back(propOf(vm, code, i));
        const CodeLook::Prop& p = look.props.back();
        for (const CodeLook::Way& w : p.ways)
            if (w.validity && (w.holder || p.kind == CodeLook::Prop::Add)) {
                look.cells.push_back(w.validity);
                vm.retainValidity(w.validity);
            }
        return p.kind != CodeLook::Prop::General || (in.opcode() != Op::GetProp && in.opcode() != Op::PutProp);
    }
    case Op::GetGlobal: case Op::GetGlobalOrUndef: case Op::PutGlobal: case Op::StrCat: case Op::NewObject: case Op::NewArray:
    case Op::Closure: case Op::JNotCode: case Op::JNotPromise: case Op::PromiseNew: case Op::JNotBuiltin: case Op::NewRegExp: case Op::SharedRegExp:
    case Op::IterInit: case Op::GenNew: {
        const std::size_t at = look.words.size();
        look.words.push_back(i);
        look.words.push_back(0);
        wordsOf(vm, code, i, look.words);
        look.words[at + 1] = look.words.size() - at - 2;
        if (in.opcode() == Op::IterInit && look.words[at + 2])
            for (const std::size_t cell : {at + 3, at + 6}) {
                look.cells.push_back(reinterpret_cast<ValidityCell*>(look.words[cell]));
                vm.retainValidity(look.cells.back());
            }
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
    case Op::IterNext: case Op::IterClose: case Op::CopyBox: case Op::ToNumber: case Op::FieldInit: case Op::ArgCount: case Op::NewTarget:
    case Op::KeysOf: case Op::ForInHas: case Op::CheckObject: case Op::IterBegin: case Op::SpreadArr: case Op::JNotScriptFn:
    case Op::JNotPlainIter: case Op::JNotArgs: case Op::JNotGen: case Op::GenAt: case Op::GenGet: case Op::GenPut: case Op::GenRun:
    case Op::GenStop: case Op::GenEnd: case Op::ReflectRead: case Op::JNotAwaited: case Op::AwaitVal: case Op::AsyncEnter:
    case Op::AsyncLeave: case Op::AsyncStop: case Op::AsyncRet: case Op::AsyncFail: case Op::AsyncIterInit: case Op::AsyncGenNext:
    case Op::GenStart: case Op::Yield: case Op::YieldDelegate: case Op::Await: case Op::GenStep: case Op::GenRaw: case Op::GenFn:
    case Op::GetIteratorObj: case Op::DelegateCall: case Op::DelegateDone: case Op::JNotPairs: case Op::IterPair:
    case Op::JNotArrayIter: case Op::JNotRest: case Op::RestList: case Op::DefPrivate: case Op::GetSuperCtorOf: case Op::SetNewTarget:
    case Op::PromiseSettle:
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
    /// Gives `code` to a helper when it is one for it.
    static void give(VM& vm, CodeBlock* code)
    {
        const std::size_t n = code->code.size();
        const bool stops = code->flags & CodeBlock::kGenerator;
        if (stops && !code->suspendMax)
            opt::planSuspends(*code);
        // (A generator that keeps nothing where it stops is planned again each time.)
        code->tries.noHelper = !vm.ctx.options.helperThreads || n < kLeast || (stops && !code->suspendMax);
        if (code->tries.noHelper || !helperTakes())
            return;
        // (Asked last: the first time they write the code that all blocks and sites share, which a short program does without.)
        if (!fits(vm, code))
            return;
        if (!Baseline::sitesReady(vm, code)) {
            code->tries.noHelper = true;
            return;
        }
        // What the templates name by its address, made now.
        Baseline::needCallTables(code);
        if (code->prof.empty())
            code->prof.assign(n + code->nparams + 2, 0);
        if (code->elemProf.empty())
            code->elemProf.assign(n, 0);
        if (code->elemKinds.empty())
            code->elemKinds.assign(n, 0);
        code->ensureGlobalRecs();
        if (code->callProf.empty())
            code->callProf.assign(n, 0);
        if (code->flags & CodeBlock::kPrivate)
            code->ensurePrivCaches();
        iterStubs();
        ropeStubs(vm);
        auto job = std::make_unique<BaseJob>(vm, code);
        CodeLook& look = job->look;
        for (std::uint32_t i = 0; i < n; i += i + 1 < n && code->code[i + 1].opcode() == Op::Cache ? 2 : 1)
            if (!Baseline::lookAt(vm, code, i, look)) {
                code->tries.noHelper = true;
                return;
            }
        look.realm = Baseline::realmOf(vm);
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
            if (when == When::Near)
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
        if (j->wrote && !Baseline::stillSo(vm, code, j->look)) {
            releaseCode(j->written.span);
            j->wrote = false;
        }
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
        return code->code.size() <= 10000 && entryStub() && !JSFunction::outOfLine(code->upvals.size()) && !(limit && codeInUse() > limit);
    }
};

bool helperWrites(const VM& vm, const CodeBlock* code) noexcept
{
    return std::any_of(vm.baseJobs.begin(), vm.baseJobs.end(), [&](const BaseJob* j) { return j->code == code; });
}

bool writeCopy(VM& vm, CodeBlock* d)
{
    const std::size_t before = vm.baseJobs.size();
    if (vm.tier1Threshold < CodeBlock::kHelperFrom)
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
    if (!now && helperWrites(vm, d)) {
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
