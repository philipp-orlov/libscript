// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The SSA tier's code generator: a third mode of `Baseline` (included from baseline_x64.cpp inside its anonymous
// namespace). See the design in the progress notes and in ssa.hpp.
//
// Each frame register owns one count of what its slot physically holds, as in the interpreter, but this code writes a
// register's slot only when something reads it there: a baseline template, a call, an exit. While it emits, `name_[r]` is
// the SSA value register r holds and `frame_[r]` what its slot holds (kNone: not known). A value is safe when it cannot be
// a cell or some slot holds it; any other value is borrowed and stays valid only until something may let go of a cell.
// Before such an event `ssaSync` writes the slots that keep every live value safe.

/// Value `v`, boxed, into `r` (a double is boxed through xmm1).
void Baseline::loadValue(std::uint32_t v, Reg r)
{
    const SVal& s = sval_[v];
    if (s.isConst) {
        a_.movImm(r, s.bits);
        return;
    }
    switch (s.rep) {
    case kRepI32:
        if (s.reg >= 0)
            a_.mov32(r, Reg(s.reg));
        else
            a_.mov32(r, slotOf(v));
        a_.or_(r, R14);
        return;
    case kRepF64:
        if (s.reg >= 0) {
            boxDoubleTo(r, s.reg, vTame_[v] == 1);
        } else {
            a_.movsdLoad(1, slotOf(v));
            boxDoubleTo(r, 1, vTame_[v] == 1);
        }
        return;
    default:
        if (s.reg >= 0)
            a_.mov(r, Reg(s.reg));
        else
            a_.mov(r, slotOf(v));
        return;
    }
}

/// A boxed value in `src` is `v`'s (whose representation is boxed).
void Baseline::storeTagged(std::uint32_t v, Reg src)
{
    const SVal& s = sval_[v];
    if (s.reg >= 0)
        a_.mov(Reg(s.reg), src);
    else if (s.slot >= 0)
        a_.mov(slotOf(v), src);
}

/// Value `v` as an int32 in the low half of `dst`, else `bad` (null: it is known to be one).
void Baseline::loadI32(std::uint32_t v, Reg dst, Label* bad)
{
    const SVal& s = sval_[v];
    if (s.isConst) {
        a_.movImm(dst, std::uint32_t(s.bits));
        if (!JSValue::raw(s.bits).isInt32())
            a_.jmp(*bad);
        return;
    }
    switch (s.rep) {
    case kRepI32:
        if (s.reg < 0)
            a_.mov32(dst, slotOf(v));
        else if (Reg(s.reg) != dst)
            a_.mov32(dst, Reg(s.reg));
        return;
    case kRepF64:
        a_.jmp(*bad);
        return;
    default:
        if (s.reg >= 0)
            a_.mov(dst, Reg(s.reg));
        else
            a_.mov(dst, slotOf(v));
        if (!known(v, kVInt)) {
            needInt(dst, *bad);
            ssaKnow(v, kVInt | kVNotCell);
        }
        return;
    }
}

/// Value `v` as a double in xmm`x`, else `bad`. Clobbers rdx, rsi.
void Baseline::loadF64(std::uint32_t v, int x, Label* bad)
{
    const SVal& s = sval_[v];
    if (s.isConst) {
        const JSValue k = JSValue::raw(s.bits);
        if (k.isInt32()) {
            a_.movImm(RDX, std::uint32_t(k.asInt32()));
            a_.cvtsi2sd32(x, RDX);
        } else if (k.isDouble()) {
            a_.movImm(RDX, s.bits - kDoubleOffset);
            a_.movqToX(x, RDX);
        } else {
            a_.jmp(*bad);
        }
        return;
    }
    switch (s.rep) {
    case kRepI32:
        if (s.reg >= 0) {
            a_.cvtsi2sd32(x, Reg(s.reg));
        } else {
            a_.mov32(RDX, slotOf(v));
            a_.cvtsi2sd32(x, RDX);
        }
        return;
    case kRepF64:
        if (s.reg >= 0) {
            if (s.reg != x)
                a_.movaps(x, s.reg);
        } else {
            a_.movsdLoad(x, slotOf(v));
        }
        return;
    default:
        if (const int n = numRegOf(v); n >= 0) {
            if (n != x)
                a_.movaps(x, n);  // (unboxed on the way into the loop, `ssaLoopNums_`)
            return;
        }
        if (s.reg >= 0)
            a_.mov(RDX, Reg(s.reg));
        else
            a_.mov(RDX, slotOf(v));
        if (known(v, kVInt)) {
            a_.cvtsi2sd32(x, RDX);
            return;
        }
        unboxDouble(x, RDX, RSI, bad);
        return;
    }
}

/// Write the slots of `regs` (with the value each register holds), and of every other live register whose value would
/// otherwise have no owner once the slots of `clobber` (1 per register) are overwritten by what comes next. New values are
/// counted first, the old contents let go of last, so nothing live is freed in between.
std::vector<unsigned> Baseline::ssaSyncSet(std::vector<unsigned> regs, const ssa::Bits& live,
                                           const std::vector<std::uint8_t>& clobber)
{
    const unsigned nregs = code_->nregs;
    std::vector<std::uint8_t> in(nregs, 0);
    std::vector<unsigned> set;
    auto add = [&](unsigned r) {
        if (in[r] || name_[r] == ssa::kNone)
            return;
        if (clobber[r] && !std::count(regs.begin(), regs.end(), r)) {
            // A live value whose only home is overwritten by the event itself: not modelled.
            ssaFailed_ = true;
            ssaWhy_ = "live across its own slot's overwrite";
            return;
        }
        in[r] = 1;
        set.push_back(r);
    };
    for (unsigned r : regs)
        add(r);
    for (bool changed = true; changed && !ssaFailed_;) {
        changed = false;
        // What the slots hold after the event.
        std::vector<std::uint32_t> owned;
        for (unsigned r = 0; r < nregs; ++r) {
            if (clobber[r])
                continue;  // written by the event (a register it reads is written for it first, and owns nothing after)
            const std::uint32_t v = in[r] ? name_[r] : frame_[r];
            if (v != ssa::kNone)
                owned.push_back(v);
        }
        std::sort(owned.begin(), owned.end());
        for (unsigned r = 0; r < nregs; ++r) {
            if (in[r] || !ssa::bitTest(live, r))
                continue;
            const std::uint32_t v = name_[r];
            if (v == ssa::kNone || !mayBeCell(v) || std::binary_search(owned.begin(), owned.end(), v))
                continue;
            if (clobber[r]) {
                ssaFailed_ = true;
                ssaWhy_ = "live in a call's window";
                return set;
            }
            add(r);
            changed = true;
        }
    }
    return set;
}

/// Write the slots of `set` (each with the value its register holds): new values counted first, the old contents let go
/// of last, so nothing live is freed in between.
void Baseline::ssaSyncEmit(const std::vector<unsigned>& set)
{
    std::vector<unsigned> todo;
    for (unsigned r : set)
        if (frame_[r] != name_[r])
            todo.push_back(r);
    if (def_) {
        // A deferred frame: the slots hold their values without counts.
        for (unsigned r : todo) {
            loadValue(name_[r], RAX);
            a_.mov(R(r), RAX);
            frame_[r] = name_[r];
        }
        return;
    }
    for (unsigned r : todo)
        if (mayBeCell(name_[r])) {
            loadValue(name_[r], RAX);
            retain(RAX);
        }
    for (unsigned r : todo) {
        loadValue(name_[r], RAX);
        const bool old = frame_[r] == ssa::kNone || mayBeCell(frame_[r]);
        if (old)
            a_.mov(RDX, R(r));
        a_.mov(R(r), RAX);
        if (old)
            release(RDX);
        frame_[r] = name_[r];
    }
}

/// Write the slots of `regs`, and of every other live register whose value would otherwise have no owner once the slots
/// of `clobber` (1 per register) are overwritten by what comes next.
void Baseline::ssaSync(std::vector<unsigned> regs, const ssa::Bits& live, const std::vector<std::uint8_t>& clobber)
{
    const std::vector<unsigned> set = ssaSyncSet(std::move(regs), live, clobber);
    if (!ssaFailed_)
        ssaSyncEmit(set);
}

/// What a handler over instruction `i` finds live is in its slots before the instruction can throw.
void Baseline::ssaAddHeld(std::uint32_t i, std::vector<unsigned>& regs) const
{
    for (std::uint16_t r : ssa_->held(i))
        if (std::find(regs.begin(), regs.end(), unsigned(r)) == regs.end())
            regs.push_back(r);
}

/// The long way of an instruction done in place: out of line, the frame as the helper wants it (what it reads, every
/// live value owned), the registers kept, the helper called; back at `join`. The slots it writes are "not known" after
/// the instruction on both ways, which is true of either. `dst`: the register the helper writes (ssa::kNone: none),
/// whose value (boxed) is taken into the instruction's value.
void Baseline::ssaColdCall(std::uint32_t i, HelperFn helper, const ssa::Bits& liveAfter, Label& entry, Label& join)
{
    const opt::Effects& e = ssa_->eff[i];
    std::vector<std::uint8_t> clobber(code_->nregs, 0);
    for (std::uint16_t r : e.wr)
        clobber[r] = 1;
    ssa::Bits keep = liveAfter;
    for (std::uint16_t r : e.wr)
        ssa::bitClear(keep, r);
    std::vector<unsigned> reads(e.rd.begin(), e.rd.end());
    ssaAddHeld(i, reads);
    const std::vector<unsigned> set = ssaSyncSet(std::move(reads), keep, clobber);
    if (ssaFailed_)
        return;
    const std::uint32_t def = e.wr.empty() ? ssa::kNone : ssa_->defBase[i];
    const unsigned dst = e.wr.empty() ? 0 : e.wr[0];
    ColdPath c{i, helper, name_, frame_, set, def, dst, &entry, &join, liveAfter, std::int8_t(def == ssa::kNone ? -1 : sval_[def].reg), {}, {}};
    for (std::uint32_t k = 1; k < e.wr.size(); ++k)
        c.more.push_back({def + k, e.wr[k], sval_[def + k].reg});
    c.kinds = ssaKindGuardsAt(i);
    c.epoch = ssaEpochKnownAt(i);
    c.promBox = promBox_ != ssa::kNone && i >= promFrom_ && i < promTo_;
    coldPaths_.push_back(std::move(c));
    // After the instruction, either way: those slots hold what the way taken left there.
    for (unsigned r : set)
        if (frame_[r] != name_[r])
            frame_[r] = ssa::kNone;
    for (std::uint16_t r : e.wr)
        frame_[r] = ssa::kNone;
}

void Baseline::emitColdPaths()
{
    for (ColdPath& c : coldPaths_) {
        a_.bind(*c.entry);
        name_ = c.name;
        frame_ = c.frame;
        ssaSyncEmit(c.set);
        ssaSaveRegs();
        a_.mov(RDI, R12);
        a_.movImm(RSI, c.i);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(c.helper));
        a_.callC(RAX);
        ssaRestoreRegs();
        a_.aluI32(7, RAX, 1);
        a_.jcc(CNE, exception(c.i));
        if (!c.kinds.empty() || c.epoch || c.promBox) {
            // The runtime may have changed the kind of an array a loop around this takes as known, or the global object
            // one takes as unchanged: then the code is left after the instruction, whose results are in their slots.
            std::vector<std::uint32_t> name = name_, frame = frame_;
            if (c.def != ssa::kNone)
                name[c.dst] = frame[c.dst] = c.def;
            for (const ColdPath::More& m : c.more)
                name[m.dst] = frame[m.dst] = m.def;
            ssaExits_.push_back(SsaExit{c.i, name, frame, c.liveAfter, Label{}, 8});
            Label& after = ssaExits_.back().label;
            if (c.epoch)
                ssaEpochSite(after);
            for (const KindGuard& k : c.kinds) {
                loadValue(k.first, RAX);
                a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(k.second == kVNumArr ? ObjClass::NumArray : ObjClass::IntArray));
                a_.jcc(CNE, after);
            }
            if (c.promBox)
                ssaPromBoxLoad(after);  // (what the runtime ran may have written the box)
        }
        const std::int8_t defHome = c.def == ssa::kNone ? std::int8_t(-1) : sval_[c.def].reg;
        for (const ColdPath::More& m : c.more) {
            if (!hasLoc(m.def))
                continue;
            // (Only boxed: `ssaIter` takes no other.)
            const std::int8_t home = sval_[m.def].reg;
            sval_[m.def].reg = m.reg;
            a_.mov(RAX, R(m.dst));
            storeTagged(m.def, RAX);
            sval_[m.def].reg = home;
        }
        if (c.def != ssa::kNone && hasLoc(c.def)) {
            sval_[c.def].reg = c.defReg;
            a_.mov(RAX, R(c.dst));
            const std::uint8_t rep = sval_[c.def].rep;
            if (rep == kRepTagged) {
                storeTagged(c.def, RAX);
            } else {
                // Not of the kind the code takes it to be: leave after the instruction (its result is in its slot).
                name_[c.dst] = c.def;
                frame_[c.dst] = c.def;
                ssaExits_.push_back(SsaExit{c.i, name_, frame_, c.liveAfter, Label{}, 1});
                Label& after = ssaExits_.back().label;
                const SVal& d = sval_[c.def];
                if (rep == kRepI32) {
                    needInt(RAX, after);
                    if (d.reg >= 0)
                        a_.mov32(Reg(d.reg), RAX);
                    else
                        a_.mov32(slotOf(c.def), RAX);
                } else {
                    unboxDouble(0, RAX, RDX, &after);
                    if (d.reg >= 0)
                        a_.movaps(d.reg, 0);
                    else
                        a_.movsdStore(slotOf(c.def), 0);
                }
            }
            sval_[c.def].reg = defHome;
        }
        a_.jmp(*c.join);
    }
}

/// An instruction run by its baseline template, on the frame: the registers it reads are written first, then every live
/// value it could let go of is given an owner; after it, the registers it wrote hold new values the frame owns.
void Baseline::ssaGeneric(std::uint32_t i, const ssa::Bits& liveAfter)
{
    const Ins& in = code_->code[i];
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    if (std::getenv("SSA_GENERIC")) {
        std::string ic;
        if (i + 1 < n_ && code_->code[i + 1].opcode() == Op::Cache && code_->code[i + 1].a != kNoCache) {
            const InlineCache& c = code_->caches[code_->code[i + 1].a];
            char buf[96];
            std::snprintf(buf, sizeof buf, " ic shape %u next %u holder %d valid %d pad %u", c.shape, c.next, c.holder != nullptr,
                          c.validity ? int(c.validity->valid) : -1, unsigned(c.pad));
            ic = buf;
            if (in.opcode() == Op::GetProp && in.c < code_->atoms.size() && code_->atoms[in.c] &&
                isString(JSValue::cell(code_->atoms[in.c])))
                ic += " ." + toUtf8(static_cast<StringCell*>(code_->atoms[in.c])->text());
        }
        std::fprintf(stderr, "ssa generic %s @%u %s prof %d%s\n",
                     code_->name ? toUtf8(static_cast<StringCell*>(code_->name)->text()).c_str() : "anon", i,
                     opName(in.opcode()), i < code_->prof.size() ? int(code_->prof[i]) : -1, ic.c_str());
    }
#endif
    const opt::Effects& e = ssa_->eff[i];
    const unsigned nregs = code_->nregs;
    std::vector<std::uint8_t> clobber(nregs, 0);
    for (std::uint16_t r : e.wr)
        clobber[r] = 1;
    const Op callOp = in.opcode();
    const bool window = callOp == Op::Call || callOp == Op::New || callOp == Op::SuperCall || callOp == Op::CallSpread ||
                        callOp == Op::NewSpread || callOp == Op::SuperSpread;
    // (The callee's register too: a bound function's target takes its place there, `unwrapBound`.)
    if (window)
        for (unsigned r = in.b; r < nregs; ++r)
            clobber[r] = 1;
    // Live after it and not written by it: these keep their values across.
    ssa::Bits keep = liveAfter;
    for (std::uint16_t r : e.wr)
        ssa::bitClear(keep, r);
    std::vector<unsigned> reads(e.rd.begin(), e.rd.end());
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    static const bool syncAll = std::getenv("SSA_SYNCALL") != nullptr;
    if (syncAll)
        for (unsigned r = 0; r < nregs; ++r)
            if (ssa::bitTest(keep, r) && !clobber[r])
                reads.push_back(r);
#endif
    ssaAddHeld(i, reads);
    ssaSync(reads, keep, clobber);
    if (ssaFailed_)
        return;
    // A call covers the registers above its operands with the callee's frame: a slot known to hold no cell is
    // overwritten without a look (`windowPlain`). A register above the parameters that still holds its entry value holds
    // undefined.
    ssaPlainWin_.assign(nregs, 0);
    if (in.opcode() == Op::Call || in.opcode() == Op::New || in.opcode() == Op::SuperCall)
        for (unsigned r = in.b + 1u; r < nregs; ++r) {
            const std::uint32_t v = frame_[r];
            if (v == ssa::kNone)
                continue;
            const SVal& s = sval_[v];
            const bool plain = s.isConst ? !JSValue::raw(s.bits).isCell()
                                         : s.rep != kRepTagged || (vKnown_[v] & kVNotCell) ||
                                               (v == r && ssa_->values[v].kind == ssa::Value::Entry && r >= firstLocal());
            ssaPlainWin_[r] = plain || neverCell_[r];
        }
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    if (std::getenv("WINDBG") && (in.opcode() == Op::Call || in.opcode() == Op::New)) {
        std::fprintf(stderr, "win %s @%u b%u argc%u nregs%u:", code_->name ? toUtf8(static_cast<StringCell*>(code_->name)->text()).c_str() : "anon", i, unsigned(in.b), unsigned(in.c), nregs);
        for (unsigned r = in.b + 2u + in.c; r < nregs; ++r)
            std::fprintf(stderr, " r%u:%s", r, frame_[r] == ssa::kNone ? "?" : ssaPlainWin_[r] ? "p" : "c");
        std::fprintf(stderr, "\n");
    }
#endif
    // A direct call in a deferred frame comes back with its result in rax and in the frame: it joins after the load below.
    Label haveResult;
    bool joined = false;
    if (CodeBlock* C = ssaDirectCallee(i)) {
        Label slow;
        ssaDirectCall(i, C, slow);
        a_.jmp(def_ ? haveResult : at_[i + length(i)]);
        a_.bind(slow);
    }
    emit(i);
    ssaPlainWin_.clear();
    a_.bind(at_[i + length(i)]);  // where the template's long way comes back
    ssaForgetShapes();
    for (unsigned r = 0; r < nregs; ++r)
        if (clobber[r])
            frame_[r] = ssa::kNone;
    if (ssa_->defBase[i] != ssa::kNone)
        for (std::size_t k = 0; k < e.wr.size(); ++k) {
            const unsigned r = e.wr[k];
            const std::uint32_t v = ssa_->defBase[i] + std::uint32_t(k);
            name_[r] = v;
            frame_[r] = v;
            if (hasLoc(v)) {
                a_.mov(RAX, R(r));
                if (k == 0 && def_) {
                    a_.bind(haveResult);
                    joined = true;
                }
                if (sval_[v].rep == kRepTagged) {
                    storeTagged(v, RAX);
                    continue;
                }
                // A result taken for a number (`ssaSpecCall`): checked here; else on after the call (exit kind 6).
                ssaExits_.push_back(SsaExit{i, name_, frame_, curLiveAfter_, Label{}});
                ssaExits_.back().kind = 6;
                Label& bad = ssaExits_.back().label;
                if (sval_[v].rep == kRepI32) {
                    needInt(RAX, bad);
                    vDef_[v] = vKnown_[v] = kVInt | kVNotCell;
                    if (sval_[v].reg >= 0)
                        a_.mov32(Reg(sval_[v].reg), RAX);
                    else
                        a_.mov32(slotOf(v), RAX);
                } else {
                    vDef_[v] = vKnown_[v] = kVNotCell;
                    const int x = sval_[v].reg >= 0 ? sval_[v].reg : 0;
                    unboxDouble(x, RAX, RDX, &bad);
                    if (sval_[v].reg < 0)
                        a_.movsdStore(slotOf(v), 0);
                }
            }
        }
    if (!joined)
        a_.bind(haveResult);
}

/// The phi moves of edge `from` -> `to`: each phi of `to` gets its input from `from` (converted to the phi's
/// representation), all read before any is written. Moves of one representation between registers and slots are put in
/// an order that reads every source before its place is written, a cycle broken through a scratch register; a move that
/// converts or loads a constant goes last, unless that would write a place another move still reads (then everything goes
/// through the stack).
void Baseline::ssaEdgeMoves(std::uint32_t from, std::uint32_t to)
{
    // The places written are the slots of phis that have them, not registers they are read in (`Keep`, `loopCache_`).
    struct Homes
    {
        std::vector<SVal>& vals;
        std::vector<std::pair<std::uint32_t, std::int8_t>> regs;
        ~Homes()
        {
            for (const auto& [p, r] : regs)
                vals[p].reg = r;
        }
    } homes{sval_, {}};
    for (std::uint32_t p : ssa_->blocks[to].phis)
        if (sval_[p].slot >= 0 && sval_[p].reg >= 0) {
            homes.regs.emplace_back(p, sval_[p].reg);
            sval_[p].reg = -1;
        }
    // On a way back, the value of a read whose slot the loop stores takes what was stored (`LoopGuards::Prop::carry`).
    const bool back = to <= from;
    if (back)
        for (const LoopGuards::Prop& c : loopGuards_[to].props)
            if (const std::uint32_t d = ssa_->defBase[c.at]; c.carry != ssa::kNone && sval_[d].slot >= 0 && sval_[d].reg >= 0) {
                homes.regs.emplace_back(d, sval_[d].reg);
                sval_[d].reg = -1;
            }
    const ssa::Block& tb = ssa_->blocks[to];
    std::size_t k = 0;
    while (k < tb.preds.size() && tb.preds[k] != from)
        ++k;
    struct Move
    {
        std::uint32_t src, dst;  // values
    };
    std::vector<Move> plain, complex;
    for (std::uint32_t p : tb.phis) {
        const std::uint32_t src = ssa_->values[p].in[k];
        if (src == p || !hasLoc(p) || (src < virt_.size() && virt_[src]))
            continue;  // (an object never made: made on the edge, `ssaEdge`)
        const SVal& a = sval_[src];
        const SVal& d = sval_[p];
        if (!a.isConst && a.rep == d.rep && a.reg == d.reg && a.slot == d.slot)
            continue;
        if (!a.isConst && a.rep == d.rep)
            plain.push_back(Move{src, p});
        else
            complex.push_back(Move{src, p});
    }
    if (back)
        for (const LoopGuards::Prop& c : loopGuards_[to].props) {
            const std::uint32_t p = ssa_->defBase[c.at];
            if (c.carry == ssa::kNone || !hasLoc(p))
                continue;
            const SVal& a = sval_[c.carry];
            const SVal& d = sval_[p];
            if (!a.isConst && a.rep == d.rep && a.reg == d.reg && a.slot == d.slot)
                continue;
            if (!a.isConst && a.rep == d.rep)
                plain.push_back(Move{c.carry, p});
            else
                complex.push_back(Move{c.carry, p});
        }
    if (plain.empty() && complex.empty())
        return;
    // A place: a register (class by representation) or a slot.
    auto place = [&](std::uint32_t v) {
        const SVal& s = sval_[v];
        if (s.reg >= 0)
            return std::int64_t(s.rep == kRepF64 ? 1000 + s.reg : s.reg);
        return std::int64_t(100000 + s.slot);
    };
    bool viaStack = false;
    for (const Move& c : complex) {
        for (const Move& m : plain)
            if (place(m.src) == place(c.dst) || (!sval_[c.src].isConst && place(c.src) == place(m.dst)))
                viaStack = true;
        for (const Move& o : complex)
            if (&o != &c && !sval_[o.src].isConst && place(o.src) == place(c.dst))
                viaStack = true;
    }
    auto fetch = [&](std::uint32_t src, std::uint32_t p) {
        switch (sval_[p].rep) {
        case kRepI32:
            loadI32(src, RAX, nullptr);
            a_.mov32(RAX, RAX);
            break;
        case kRepF64:
            loadF64(src, 0, nullptr);
            a_.movqFromX(RAX, 0);
            break;
        default:
            loadValue(src, RAX);
            break;
        }
    };
    auto put = [&](std::uint32_t p) {
        const SVal& d = sval_[p];
        if (d.rep == kRepF64) {
            if (d.reg >= 0)
                a_.movqToX(d.reg, RAX);
            else
                a_.mov(slotOf(p), RAX);
        } else if (d.reg >= 0) {
            a_.mov(Reg(d.reg), RAX);
        } else {
            a_.mov(slotOf(p), RAX);
        }
    };
    if (viaStack) {
        std::vector<Move> all = plain;
        all.insert(all.end(), complex.begin(), complex.end());
        const std::int32_t room = std::int32_t((8 * all.size() + 15) & ~std::size_t(15));
        a_.aluI(5, RSP, room);
        moveRoom_ = room;
        for (std::size_t m = 0; m < all.size(); ++m) {
            fetch(all[m].src, all[m].dst);
            a_.mov(mem(RSP, std::int32_t(8 * m)), RAX);
        }
        for (std::size_t m = 0; m < all.size(); ++m) {
            a_.mov(RAX, mem(RSP, std::int32_t(8 * m)));
            put(all[m].dst);
        }
        moveRoom_ = 0;
        a_.aluI(0, RSP, room);
        return;
    }
    // One plain move: from a place to a place of the same representation. `tmpFrom`: the source is the scratch.
    auto move = [&](std::uint32_t src, std::uint32_t dst, bool tmpFrom) {
        const SVal& a = sval_[src];
        const SVal& d = sval_[dst];
        if (d.rep == kRepF64) {
            const int x = tmpFrom ? 1 : (a.reg >= 0 ? a.reg : -1);
            if (x < 0) {
                if (d.reg >= 0)
                    a_.movsdLoad(d.reg, slotOf(src));
                else {
                    a_.mov(RAX, slotOf(src));
                    a_.mov(slotOf(dst), RAX);
                }
            } else if (d.reg >= 0) {
                if (d.reg != x)
                    a_.movaps(d.reg, x);
            } else {
                a_.movsdStore(slotOf(dst), x);
            }
            return;
        }
        Reg r;
        if (tmpFrom)
            r = RCX;
        else if (a.reg >= 0)
            r = Reg(a.reg);
        else {
            a_.mov(RAX, slotOf(src));
            r = RAX;
        }
        if (d.reg >= 0)
            a_.mov(Reg(d.reg), r);
        else
            a_.mov(slotOf(dst), r);
    };
    std::vector<Move> pending = plain;
    std::vector<std::uint8_t> fromTmp(pending.size(), 0);  // the move's source is in the scratch of its class
    while (!pending.empty()) {
        bool progress = false;
        for (std::size_t m = 0; m < pending.size(); ++m) {
            const std::int64_t d = place(pending[m].dst);
            bool read = false;
            for (std::size_t o = 0; o < pending.size() && !read; ++o)
                read = o != m && !fromTmp[o] && place(pending[o].src) == d;
            if (read)
                continue;
            move(pending[m].src, pending[m].dst, fromTmp[m] != 0);
            pending.erase(pending.begin() + std::ptrdiff_t(m));
            fromTmp.erase(fromTmp.begin() + std::ptrdiff_t(m));
            progress = true;
            break;
        }
        if (progress)
            continue;
        // Every place written is still read: a cycle. The first destination's contents go to the scratch, and the move
        // that reads them reads the scratch.
        const std::uint32_t dv = pending[0].dst;
        const SVal& d = sval_[dv];
        const std::int64_t dp = place(dv);
        if (d.rep == kRepF64) {
            if (d.reg >= 0)
                a_.movaps(1, d.reg);
            else
                a_.movsdLoad(1, slotOf(dv));
        } else if (d.reg >= 0) {
            a_.mov(RCX, Reg(d.reg));
        } else {
            a_.mov(RCX, slotOf(dv));
        }
        for (std::size_t o = 0; o < pending.size(); ++o)
            if (!fromTmp[o] && place(pending[o].src) == dp)
                fromTmp[o] = 1;
    }
    for (const Move& c : complex) {
        fetch(c.src, c.dst);
        put(c.dst);
    }
}

/// Leave block `from` for block `to`: a back edge looks at the interrupt flag, puts in the slots the loop's head takes as
/// given, and moves the phis; a forward edge moves the phis and leaves its frame state for the join.
/// On a way into loop header `to` from before the loop: its checks (`loopGuards_`). One that fails leaves at the head,
/// where the frame is what it is here.
void Baseline::ssaLoopGuards(std::uint32_t from, std::uint32_t to)
{
    const LoopGuards& lg = loopGuards_[to];
    if (lg.ints.empty() && lg.arrays.empty() && lg.typed.empty() && lg.intParams.empty() && lg.globals.empty() &&
        lg.kinds.empty() && lg.shapes.empty() && !lg.epoch && lg.strs.empty() && lg.protoSlots.empty() && lg.getters.empty() &&
        lg.props.empty() && lg.news.empty() && lg.box == ssa::kNone && lg.nums.empty())
        return;
    const ssa::Block& tb = ssa_->blocks[to];
    const ssa::Bits live = liveBefore_;
    liveBefore_ = tb.liveIn;
    exitAt_ = -1;
    Label& bad = ssaExit(tb.start);
    exitAt_ = -1;
    liveBefore_ = live;
    for (std::uint32_t p : lg.ints)
        for (std::size_t k = 0; k < tb.preds.size(); ++k) {
            const std::uint32_t v = ssa_->values[p].in[k];
            if (tb.preds[k] != from || v == p || known(v, kVInt))
                continue;
            if (sval_[v].rep == kRepI32)
                continue;
            loadValue(v, RAX);
            needInt(RAX, bad);
            ssaKnow(v, kVInt | kVNotCell);
        }
    if (lg.epoch)
        ssaEpochSite(bad);
    for (std::uint32_t i : lg.globals) {
        ssaGlobalRead(i, bad);
        storeTagged(ssa_->defBase[i], RAX);
    }
    if (lg.box != ssa::kNone)
        ssaPromBoxLoad(bad);
    for (std::uint32_t v : lg.strs) {
        loadValue(v, RAX);
        needString(RAX, bad);
    }
    ssaProtoGuards(lg, bad);
    for (const auto& [v, i] : lg.getters)
        ssaGetterGuard(v, i, bad);
    for (std::uint32_t v : lg.intParams)
        if (!known(v, kVInt)) {
            loadValue(v, RAX);
            needInt(RAX, bad);
            ssaKnow(v, kVInt | kVNotCell);
        }
    for (std::uint32_t v : lg.nums)
        if (!known(v, kVInt)) {
            loadValue(v, RAX);
            a_.cmp(RAX, RBP);
            a_.jcc(CB, bad);  // below the first double: not a number (unboxed after the moves, `ssaLoadLoopCache`)
        }
    for (std::uint32_t v : lg.arrays)
        if (!known(v, kVArray)) {
            loadValue(v, RAX);
            ssaNeedArray(v, RAX, ObjClass::Array, bad);
        }
    for (std::uint32_t v : lg.typed)
        if (!known(v, kVTyped)) {
            loadValue(v, RAX);
            ssaNeedTyped(v, RAX, ElemKind(typedKind_[v]), bad);
        }
    Label* otherKind = nullptr;
    for (const KindGuard& k : lg.kinds)
        if (!known(k.first, k.second)) {
            if (!otherKind) {
                // (Exit kind 7: no place has failed, and the next compile knows the kinds its places have met.)
                ssaExits_.push_back(SsaExit{tb.start, name_, frame_, tb.liveIn, Label{}, 7});
                otherKind = &ssaExits_.back().label;
            }
            loadValue(k.first, RAX);
            needObjV(k.first, RAX, *otherKind);
            a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(k.second == kVNumArr ? ObjClass::NumArray : ObjClass::IntArray));
            a_.jcc(CNE, *otherKind);
            ssaKnow(k.first, std::uint8_t(kVObj | k.second));
        }
    for (const auto& [v, shape] : lg.shapes)
        if (vShape_[v] != shape) {
            if (!otherKind) {
                ssaExits_.push_back(SsaExit{tb.start, name_, frame_, tb.liveIn, Label{}, 7});
                otherKind = &ssaExits_.back().label;
            }
            loadValue(v, RAX);
            needCellV(v, RAX, *otherKind);
            a_.cmpI32(mem(RAX, 0), std::int32_t(shape));
            a_.jcc(CNE, *otherKind);
            ssaKnow(v, kVObj, shape);
        }
    for (const LoopGuards::Prop& p : lg.props)
        ssaHoistedProp(p, bad, false);
    for (std::uint32_t j : lg.codes)
        ssaCodeTest(j, bad);
    for (std::uint32_t j : lg.news) {
        SsaNew np;
        if (ssaNewPlan(j, &np))
            ssaNewGuards(ssaValueBefore(j, code_->code[j].b), np, bad);
        else
            a_.jmp(bad);
    }
}

/// Read once on the way into its loop: own data property `p` of an object of its shape (checked first when `checkShape`),
/// into the place of the read's value; one taken for an int32 is checked to be one.
void Baseline::ssaHoistedProp(const LoopGuards::Prop& p, Label& bad, bool checkShape)
{
    const std::uint32_t d = ssa_->defBase[p.at];
    loadValue(p.obj, RAX);
    if (p.index == LoopGuards::kLenIndex) {
        // The length of an array: a constant is one for good; a value is checked to be one (of values, int32s or doubles).
        if (!sval_[p.obj].isConst && !known(p.obj, kVArray) && !known(p.obj, kVIntArr) && !known(p.obj, kVNumArr)) {
            Label array;
            needObject(RAX, bad);
            a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Array));
            a_.jcc(CE, array);
            a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::IntArray));
            a_.jcc(CB, bad);  // (an array of int32s or of doubles has the classes from there up)
            a_.bind(array);
        } else {
            // (An array known as one may have become sparse since, `makeSparse`: its `length` is not in the cell.)
            a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::SparseArray));
            a_.jcc(CE, bad);
        }
        a_.mov32(RAX, mem(RAX, kArrayLength));
        a_.test32(RAX, RAX);
        a_.jcc(CS, bad);  // past int32
        const SVal& s = sval_[d];
        if (s.rep == kRepI32) {
            if (s.reg >= 0)
                a_.mov32(Reg(s.reg), RAX);
            else if (s.slot >= 0)
                a_.mov32(slotOf(d), RAX);
        } else if (s.rep == kRepF64) {
            const int x = s.reg >= 0 ? s.reg : 0;
            a_.cvtsi2sd32(x, RAX);
            if (s.reg < 0 && s.slot >= 0)
                a_.movsdStore(slotOf(d), x);
        } else {
            a_.or_(RAX, R14);
            storeTagged(d, RAX);
        }
        return;
    }
    if (checkShape) {
        a_.test(RAX, R15);
        a_.jcc(CNE, bad);
        a_.cmpI32(mem(RAX, 0), std::int32_t(p.shape));
        a_.jcc(CNE, bad);
    }
    a_.mov(RAX, slotMem(p.shape, p.index, RAX));
    const SVal& s = sval_[d];
    if (s.rep == kRepI32) {
        needInt(RAX, bad);
        if (s.reg >= 0)
            a_.mov32(Reg(s.reg), RAX);
        else if (s.slot >= 0)
            a_.mov32(slotOf(d), RAX);
    } else if (s.rep == kRepF64) {
        // (A number: an int32 becomes its double out of line, as at the read in place.)
        const int x = s.reg >= 0 ? s.reg : 0;
        unboxDouble(x, RAX, RDX, &bad);
        if (s.reg < 0 && s.slot >= 0)
            a_.movsdStore(slotOf(d), x);
    } else {
        if (p.expect) {
            a_.movImm(RCX, p.expect);
            a_.cmp(RAX, RCX);
            a_.jcc(CNE, bad);
        }
        storeTagged(d, RAX);
    }
}

/// Whether the code of block `to` comes right after that of `from`.
bool Baseline::ssaNextBlock(std::uint32_t from, std::uint32_t to) const
{
    for (std::uint32_t b = from + 1; b < to; ++b)
        if (ssa_->blocks[b].reached)
            return false;
    return to > from;
}

/// Whether the way from `from` to `to` is a jump and nothing else.
bool Baseline::ssaPlainEdge(std::uint32_t from, std::uint32_t to) const
{
    const ssa::Block& tb = ssa_->blocks[to];
    if (to <= from || tb.loopHeader || !loopCache_[to].empty())
        return false;
    std::size_t k = 0;
    while (k < tb.preds.size() && tb.preds[k] != from)
        ++k;
    for (std::uint32_t p : tb.phis) {
        const std::uint32_t src = ssa_->values[p].in[k];
        if (src < virt_.size() && virt_[src] && src != p)
            return false;  // (made on the edge)
        if (src == p || !hasLoc(p))
            continue;
        const SVal& a = sval_[src];
        SVal d = sval_[p];
        if (d.slot >= 0)
            d.reg = -1;  // (its register is for where it is read: `Keep`)
        if (a.isConst || a.rep != d.rep || a.reg != d.reg || a.slot != d.slot)
            return false;
    }
    return true;
}

/// Whether the way back to loop head `to` has a carried double (`LoopGuards::Prop::carry`) whose NaN may be any NaN: the
/// read it stands for is taken as tame, so the way back makes it so.
bool Baseline::ssaWildCarry(std::uint32_t to, const LoopGuards::Prop& c) const
{
    (void)to;
    if (c.carry == ssa::kNone)
        return false;
    const std::uint32_t d = ssa_->defBase[c.at];
    return hasLoc(d) && sval_[d].rep == kRepF64 && !tameIn(c.carry);
}

/// After the moves of a way back to `to`: a carried double that may be any NaN is made the canonical NaN where it is one,
/// in the place the head reads it.
void Baseline::ssaTameCarries(std::uint32_t to)
{
    for (const LoopGuards::Prop& c : loopGuards_[to].props) {
        if (!ssaWildCarry(to, c))
            continue;
        const std::uint32_t d = ssa_->defBase[c.at];
        Label ok;
        if (sval_[d].slot >= 0) {  // (the slot is the place written, `ssaEdgeMoves`)
            a_.movsdLoad(1, slotOf(d));
            a_.ucomisd(1, 1);
            a_.jcc(CNP, ok);
            a_.movImm(RAX, kCanonicalNaN);
            a_.mov(slotOf(d), RAX);
            if (sval_[d].reg >= 0)
                a_.movqToX(sval_[d].reg, RAX);
        } else {
            a_.ucomisd(sval_[d].reg, sval_[d].reg);
            a_.jcc(CNP, ok);
            a_.movImm(RAX, kCanonicalNaN);
            a_.movqToX(sval_[d].reg, RAX);
        }
        a_.bind(ok);
    }
}

/// A way back to a loop's head that moves nothing (the phis' values are where the head has them, and the frame is as the
/// head takes it): one jump, when the place for the interrupt jump is at the head (`Asm::kPollAtHead`).
bool Baseline::ssaPlainBackEdge(std::uint32_t from, std::uint32_t to) const
{
    const ssa::Block& tb = ssa_->blocks[to];
    if (to > from || !tb.loopHeader || !ssaPollAtHead())
        return false;
    for (unsigned r = 0; r < code_->nregs; ++r)
        if (headerFrame_[to][r] != ssa::kNone && frame_[r] != headerFrame_[to][r])
            return false;
    std::size_t k = 0;
    while (k < tb.preds.size() && tb.preds[k] != from)
        ++k;
    for (std::uint32_t p : tb.phis) {
        const std::uint32_t src = ssa_->values[p].in[k];
        if (src == p || !hasLoc(p))
            continue;
        const SVal& a = sval_[src];
        SVal d = sval_[p];
        if (d.slot >= 0)
            d.reg = -1;  // (as `ssaEdgeMoves` writes it)
        if (a.isConst || a.rep != d.rep || a.reg != d.reg || a.slot != d.slot)
            return false;
    }
    for (const LoopGuards::Prop& c : loopGuards_[to].props)
        if (c.carry != ssa::kNone && hasLoc(ssa_->defBase[c.at])) {
            const SVal& a = sval_[c.carry];
            SVal d = sval_[ssa_->defBase[c.at]];
            if (d.slot >= 0)
                d.reg = -1;
            if (a.isConst || a.rep != d.rep || a.reg != d.reg || a.slot != d.slot || ssaWildCarry(to, c))
                return false;
        }
    return true;
}

/// Whether no instruction of the loop at `h` can change the shape of an object: all made here, and each of a kind that
/// writes no property and runs no other code.
std::uint32_t Baseline::ssaValueBefore(std::uint32_t j, unsigned r) const
{
    const ssa::Graph& g = *ssa_;
    const std::uint32_t b = j < g.blockOf.size() ? g.blockOf[j] : ssa::kNone;
    if (b == ssa::kNone || !g.blocks[b].reached || r >= code_->nregs)
        return ssa::kNone;
    const ssa::Block& bl = g.blocks[b];
    std::uint32_t before[64];
    std::size_t n = 0;
    for (std::uint32_t i = bl.start; i < j && n < 64; i = opt::nextOf(*code_, i))
        before[n++] = i;
    if (n == 64)
        return ssa::kNone;
    while (n-- > 0) {
        const std::uint32_t i = before[n];
        const Ins& in = code_->code[i];
        if (in.opcode() == Op::Mov) {
            if (in.a == r)
                r = in.b;  // (a copy names the value it copies)
            continue;
        }
        const opt::Effects& e = ssa_->eff[i];
        for (std::size_t k = 0; k < e.wr.size(); ++k)
            if (e.wr[k] == r)
                return g.defBase[i] == ssa::kNone ? ssa::kNone : g.defBase[i] + std::uint32_t(k);
    }
    return r < bl.nameIn.size() ? bl.nameIn[r] : ssa::kNone;
}

/// `LoopGuards::strs`: in each loop with checks on the way in, the values its string reads read of that are there before
/// it (made before it, or a global read once before it or a loop around it).
void Baseline::ssaPlanStrings()
{
    const ssa::Graph& g = *ssa_;
    const std::uint32_t nb = std::uint32_t(g.blocks.size());
    strLoops_.clear();
    protoKnown_.assign(n_, 0);
    for (std::uint32_t h = 1; h < nb; ++h) {
        const ssa::Block& hb = g.blocks[h];
        if (!hb.reached || !hb.loopHeader || hb.noEntry || ssaOn_ < 2 ||
            (hb.start < code_->prof.size() && (code_->prof[hb.start] & opt::kProfFailed)))
            continue;
        auto before = [&](std::uint32_t v) {
            if (v == ssa::kNone || sval_[v].isConst || sval_[v].rep != kRepTagged)
                return false;
            const ssa::Value& sv = g.values[v];
            if (sv.kind == ssa::Value::Entry)
                return true;
            if (sv.kind == ssa::Value::Phi)
                return g.blocks[sv.at].start < hb.start || g.blocks[sv.at].start >= hb.loopEnd;
            if (sv.at < hb.start || sv.at >= hb.loopEnd)
                return true;
            // A global read once on the way into this loop or one around it (stored before these checks).
            if (code_->code[sv.at].opcode() != Op::GetGlobal || !ssaHoisted_[sv.at])
                return false;
            for (std::uint32_t o = 1; o <= h; ++o) {
                const ssa::Block& ob = g.blocks[o];
                if (ob.loopHeader && ob.start <= hb.start && hb.start < ob.loopEnd &&
                    std::find(loopGuards_[o].globals.begin(), loopGuards_[o].globals.end(), sv.at) != loopGuards_[o].globals.end())
                    return true;
            }
            return false;
        };
        std::vector<std::uint32_t>& strs = loopGuards_[h].strs;
        for (std::uint32_t i = hb.start; i < hb.loopEnd && i < n_; i = ssaLoopNext(h, i)) {
            const Ins& in = code_->code[i];
            unsigned r = 0xFFFF;
            if (in.opcode() == Op::GetElem && ssaStringSite(i))
                r = in.b;
            // (A read that has run: one that has not, of a name String.prototype has too (`this.at` on a cold path), says
            // nothing of its base, and a check of it on the way in would fail every time.)
            else if (in.opcode() == Op::GetProp && ssaStringProtoIndex(i) >= 0 && ssaPrimitiveProto(i) == vm_.protos.string &&
                     i < code_->prof.size() && code_->prof[i])
                r = in.b;
            else if (in.opcode() == Op::Call && in.c >= 1 && (ssaCharCodeCallee(i) || (ssaStrTestCallee(i) && ssaStrTestConst(i))))
                r = in.b + 1u;
            if (r == 0xFFFF || !native_[i])
                continue;
            const std::uint32_t v = ssaValueBefore(i, r);
            if (before(v) && std::find(strs.begin(), strs.end(), v) == strs.end())
                strs.push_back(v);
        }
        if (!strs.empty())
            strLoops_.push_back(h);
        if (!vm_.protos.string || !ssaLoopKeepsShapes(h))
            continue;
        JSObject* sp = vm_.protos.string;
        for (std::uint32_t i = hb.start; i < hb.loopEnd && i < n_; i = ssaLoopNext(h, i)) {
            if (code_->code[i].opcode() != Op::GetProp || !native_[i] || protoKnown_[i] || ssaPrimitiveProto(i) != sp)
                continue;
            const std::int32_t at = ssaStringProtoIndex(i);
            if (at < 0)
                continue;
            const std::uint32_t index = std::uint32_t(at);
            JSValue* inl = sp->inl();
            const JSValue held = index < sp->h.aux ? inl[index] : sp->slots[index - sp->h.aux];
            auto& ps = loopGuards_[h].protoSlots;
            if (std::find_if(ps.begin(), ps.end(), [&](const auto& e) { return e.first == index; }) == ps.end())
                ps.emplace_back(index, held.bits);
            protoKnown_[i] = 1;
        }
    }
}

/// Whether value `v` is function `f`: read of String.prototype in a loop that checked the slot on the way in.
bool Baseline::ssaCalleeKnown(std::uint32_t v, JSFunction* f) const
{
    if (v == ssa::kNone || sval_[v].isConst || ssa_->values[v].kind != ssa::Value::Def)
        return false;
    const std::uint32_t at = ssa_->values[v].at;
    if (at >= protoKnown_.size() || !protoKnown_[at] || ssa_->defBase[at] != v)
        return false;
    JSObject* sp = vm_.protos.string;
    const std::int32_t index = ssaStringProtoIndex(at);
    if (index < 0)
        return false;
    const JSValue held = std::uint32_t(index) < sp->h.aux ? sp->inl()[index] : sp->slots[index - sp->h.aux];
    return held.bits == toJSValue(f).bits;
}

/// `LoopGuards::protoSlots`: String.prototype in the shape it has now, and each slot holding what it holds now.
void Baseline::ssaProtoGuards(const LoopGuards& lg, Label& bad)
{
    if (lg.protoSlots.empty())
        return;
    JSObject* sp = vm_.protos.string;
    holdValue(toJSValue(sp));
    a_.movImm(RAX, toJSValue(sp).bits);
    a_.cmpI32(mem(RAX, 0), std::int32_t(sp->h.shape));
    a_.jcc(CNE, bad);
    for (const auto& [index, bits] : lg.protoSlots) {
        holdValue(JSValue::raw(bits));
        a_.mov(RCX, slotMem(sp->h.shape, index));
        a_.movImm(RSI, bits);
        a_.cmp(RCX, RSI);
        a_.jcc(CNE, bad);
    }
}

/// One of `LoopGuards::getters`: the value passes its `JNotGetter`'s test (`getterTest`).
void Baseline::ssaGetterGuard(std::uint32_t v, std::uint32_t i, Label& bad)
{
    loadValue(v, RAX);
    if (code_->code[i].opcode() == Op::JNotArgs)
        argsListTest(RAX, code_->code[i].b, bad);
    else
        getterTest(RAX, i, bad);
}

/// The instructions only the miss path of the `JNotGetter` at `i` runs, as [from, to): from the end of the getter's body run
/// in place (code never reached, then the second way out of the test) to where the body jumps past it, entered from nowhere
/// else. False when the code is not of that form.
/// Whether block `p` ends in a `JNotCode` whose test is known to pass when the code is made (a constant function of that
/// code: `ssaEmit` makes no test of it), so that its second way is never taken.
bool Baseline::ssaSureCodeTest(std::uint32_t p) const
{
    const ssa::Graph& g = *ssa_;
    if (p >= g.blocks.size() || !g.blocks[p].reached)
        return false;
    const std::uint32_t i = g.blocks[p].last;
    if (i >= n_ || code_->code[i].opcode() != Op::JNotCode)
        return false;
    const Ins& in = code_->code[i];
    const JSValue want = code_->consts[in.b];
    const std::uint32_t vf = ssaValueBefore(i, in.a);
    if (vf == ssa::kNone || !sval_[vf].isConst)
        return false;
    const JSValue kf = JSValue::raw(sval_[vf].bits);
    if (!want.isInt32())
        return kf.bits == want.bits;
    CodeBlock* callee = vm_.codeByUid(std::uint64_t(want.asInt32()));
    return callee && isFunction(kf) && static_cast<JSFunction*>(asObject(kf))->code == callee;
}

bool Baseline::ssaGetterMiss(std::uint32_t i, std::uint32_t& from, std::uint32_t& to) const
{
    const ssa::Graph& g = *ssa_;
    const std::uint32_t b = i < g.blockOf.size() ? g.blockOf[i] : ssa::kNone;
    if (b == ssa::kNone || g.blocks[b].last != i || g.blocks[b].succs.size() != 2)
        return false;
    const ssa::Block& miss = g.blocks[g.blocks[b].succs[1]];
    if (miss.start <= i)
        return false;
    // (Its only way in is the test's, or a callee test before it that never fails: a spread call run in place.)
    for (std::uint32_t p : miss.preds)
        if (p != b && !ssaSureCodeTest(p))
            return false;
    // The last block run before it (only code never reached between them) ends with the body's jump past it.
    std::uint32_t body = ssa::kNone;
    for (std::uint32_t q = 0; q < g.blocks.size(); ++q) {
        const ssa::Block& qb = g.blocks[q];
        if (qb.reached && qb.start < qb.end && qb.end <= miss.start && qb.start > i && (body == ssa::kNone || qb.end > g.blocks[body].end))
            body = q;
    }
    if (body == ssa::kNone || code_->code[g.blocks[body].last].opcode() != Op::Jmp || g.blocks[body].succs.size() != 1)
        return false;
    for (std::uint32_t q = 0; q < g.blocks.size(); ++q)
        if (g.blocks[q].reached && g.blocks[q].start >= g.blocks[body].end && g.blocks[q].start < miss.start)
            return false;
    const std::uint32_t join = g.blocks[g.blocks[body].succs[0]].start;
    if (join <= miss.start)
        return false;
    for (std::uint32_t q = 0; q < g.blocks.size(); ++q) {
        const ssa::Block& qb = g.blocks[q];
        if (qb.start < miss.start || qb.start >= join)
            continue;
        if (qb.loopHeader)
            return false;
        for (std::uint32_t p : qb.preds)
            if (p != b && (g.blocks[p].start < miss.start || g.blocks[p].start >= join) && !ssaSureCodeTest(p))
                return false;
    }
    from = g.blocks[body].end;  // (with the code never reached before it)
    to = join;
    return true;
}

bool Baseline::ssaLoopKeepsShapes(std::uint32_t h, bool stores) const
{
    const ssa::Block& hb = ssa_->blocks[h];
    for (std::uint32_t i = hb.start; i < hb.loopEnd && i < n_; i = ssaLoopNext(h, i)) {
        if (i < ssa_->blockOf.size() && ssa_->blockOf[i] != ssa::kNone && !ssa_->blocks[ssa_->blockOf[i]].reached)
            continue;  // (not in this code: a guard's call the long way, which the guard leaves for)
        if (!native_[i])
            return false;
        switch (code_->code[i].opcode()) {
        case Op::GetProp:
        case Op::GetElem:
            if (ssaColdRead(i)) {
                return false;  // (it may call a getter)
            }
            break;
        case Op::Call: {
            // A string method done in place (`ssaCharCode`, `ssaStrTest`), or a Math function of numbers (`ssaMathCall`:
            // anything else leaves the code): no script runs, no shape changes.
            auto* self = const_cast<Baseline*>(this);
            if (!self->ssaCharCodeCallee(i) && !(self->ssaStrTestCallee(i) && self->ssaStrTestConst(i)) &&
                !(i < subEqOf_.size() && subEqOf_[i]) && !(i < mathOf_.size() && mathOf_[i]))
                return false;
            break;
        }
        case Op::Nop: case Op::Cache: case Op::Mov: case Op::LoadK: case Op::LoadInt: case Op::LoadUndef: case Op::LoadNull:
        case Op::LoadTrue: case Op::LoadFalse: case Op::LoadHole: case Op::LoadUninit: case Op::CheckInit: case Op::GetGlobal:
        case Op::FnBox: case Op::ProxyPart: case Op::TrapResult:
        case Op::GenAt: case Op::GenGet: case Op::GenPut: case Op::GenRun: case Op::GenStop: case Op::GenRaw: case Op::GenEnd: case Op::GenFn:
        case Op::GetBox: case Op::GetUpval: case Op::Add: case Op::Sub: case Op::Mul: case Op::Div: case Op::Mod:
        case Op::BitAnd: case Op::BitOr: case Op::BitXor: case Op::Shl: case Op::Shr: case Op::UShr: case Op::Lt: case Op::Le:
        case Op::Gt: case Op::Ge: case Op::StrictEq: case Op::StrictNe: case Op::AddI: case Op::SubI: case Op::MulI:
        case Op::ModI: case Op::BitAndI: case Op::BitOrI: case Op::BitXorI: case Op::ShlI: case Op::ShrI: case Op::UShrI:
        case Op::Neg: case Op::ToNumber: case Op::ToNumeric: case Op::Not: case Op::BitNot: case Op::Inc: case Op::Dec:
        case Op::Jmp: case Op::JTrue: case Op::JFalse: case Op::JNullish: case Op::JNotNullish: case Op::JUndefined:
        case Op::JNotUndefined: case Op::JHole: case Op::JLt: case Op::JLe: case Op::JGt: case Op::JGe: case Op::JNotLt:
        case Op::JNotLe: case Op::JNotGt: case Op::JNotGe: case Op::JStrictNe: case Op::JStrictEq: case Op::JLtI: case Op::JLeI:
        case Op::JGtI: case Op::JGeI: case Op::JNotLtI: case Op::JNotLeI: case Op::JNotGtI: case Op::JNotGeI:
        case Op::JStrictNeI: case Op::JStrictEqI:
        case Op::Eq: case Op::Ne: case Op::JEq: case Op::JNe:  // (in place between primitives; an object leaves the code)
        case Op::New:
        case Op::NewThis:     // (made in place: a new object of its own shape; what an allocation may run is queued as jobs)
        case Op::JNotArrayIter:
        case Op::JNotRest:
        case Op::JNotGetter:  // (a test; the getter's body run in place is looked at as the loop's own code)
        case Op::JNotArgs:    // (likewise the list test of a call run in place)
        case Op::JNotPairs:
        case Op::JNotAwaited: case Op::AwaitVal:
            break;
        case Op::PutProp:
            // A store into a property the object has (`ssaPutFast`): its shape stays, and no other object's changes.
            // What the slot held is another matter: only for a caller that asks for shapes alone.
            if (!stores || !ssaPutFast(i))
                return false;
            break;
        case Op::JNotCode:    // (a callee test that never fails, or one that leaves the code: no other way here)
            if (ssa::guardExits(*code_, i))
                break;
            if (i >= ssa_->blockOf.size() || ssa_->blocks[ssa_->blockOf[i]].last != i || !ssaSureCodeTest(ssa_->blockOf[i]))
                return false;
            break;
        default:
            return false;
        }
    }
    return true;
}

/// Such a way, its jump made by the caller: the block it leads to learns what holds here.
void Baseline::ssaTakePlainEdge(std::uint32_t to)
{
    edgeIn_[to].push_back(EdgeState{frame_, ssaFacts()});
}

/// `last`: the last code of block `from`, which may fall into the next one.
void Baseline::ssaEdge(std::uint32_t from, std::uint32_t to, bool last)
{
    const ssa::Block& tb = ssa_->blocks[to];
    const unsigned nregs = code_->nregs;
    if (to > from) {
        // What the loop's checks prove holds on this edge only: code emitted after it may be on another way. (The shapes
        // too: the other way out of a test before the loop, taken by an object the loop never sees, has checked none,
        // and a read after the loop would take the slot of the loop's shape from it.)
        const std::vector<std::uint8_t> known = tb.loopHeader ? vKnown_ : std::vector<std::uint8_t>{};
        const std::vector<std::uint32_t> shapes = tb.loopHeader ? vShape_ : std::vector<std::uint32_t>{};
        if (tb.loopHeader)
            ssaLoopGuards(from, to);
        // A phi that takes an object never made (out of a loop whose head is a phi of such): made here, into the slot of
        // the phi's register, then moved after the others.
        std::vector<std::pair<std::uint32_t, unsigned>> made;
        if (!tb.loopHeader && !virt_.empty()) {
            std::size_t k = 0;
            while (k < tb.preds.size() && tb.preds[k] != from)
                ++k;
            for (std::uint32_t p : tb.phis) {
                const std::uint32_t src = k < ssa_->values[p].in.size() ? ssa_->values[p].in[k] : ssa::kNone;
                if (src == ssa::kNone || src == p || src >= virt_.size() || !virt_[src])
                    continue;
                const unsigned r = ssa_->values[p].reg;
                ssaMakeVirtual(from, src, r);
                if (ssaFailed_)
                    return;
                made.emplace_back(p, r);
            }
        }
        ssaEdgeMoves(from, to);
        for (const auto& [p, r] : made)
            if (hasLoc(p)) {
                a_.mov(RAX, R(r));
                storeTagged(p, RAX);
            }
        ssaLoadLoopCache(to);
        edgeIn_[to].push_back(EdgeState{frame_, ssaFacts()});
        if (tb.loopHeader) {
            vKnown_ = known;
            vShape_ = shapes;
        }
        if (!last || !ssaNextBlock(from, to))
            a_.jmp(blockLabel_[to]);
        return;
    }
    // A back edge. The names here are the loop's: a register the head takes as in its slot is one the loop does not write.
    const std::vector<std::uint32_t> before = frame_;
    auto finish = [&]() {
        std::vector<unsigned> repair;
        for (unsigned r = 0; r < nregs; ++r)
            if (headerFrame_[to][r] != ssa::kNone && frame_[r] != headerFrame_[to][r])
                repair.push_back(r);
        if (!repair.empty())
            ssaSync(repair, tb.liveIn, std::vector<std::uint8_t>(nregs, 0));
        ssaEdgeMoves(from, to);
        ssaTameCarries(to);
        a_.jmp(blockLabel_[to]);
    };
    if (ssaPollAtHead()) {
        finish();  // (the place is at the head)
        return;
    }
    if (Asm::kPatchesPoll && !*vm_.interruptSet) {
        // The host has no interrupt handler: no look at its flag. When it sets one, a jump is written over the
        // instruction that comes next (`VM::interruptArmed`): out to the baseline code at the loop's head, which counts
        // down to the handler, and this code makes way for code that looks (exit kind 7).
        ssaExits_.push_back(SsaExit{tb.start, name_, frame_, tb.liveIn, Label{}});
        ssaExits_.back().kind = 7;
        if (!epochSites_.empty() && epochSites_.back().first == a_.here())
            a_.nop();  // (that instruction is an epoch check's)
        pollSites_.emplace_back(a_.patchSite(), &ssaExits_.back().label);
        finish();
        return;
    }
    Label tick;
    a_.mov(RDX, mem(R12, kVmInterruptSet));
    a_.cmpI32(mem(RDX, 0), 0);
    a_.jcc(CNE, tick);
    finish();
    // The host has an interrupt handler: count down to the next look at it.
    a_.bind(tick);
    frame_ = before;
    Label due;
    a_.mov32(RDX, mem(R12, kVmTicks));
    a_.aluI32(5, RDX, 1);
    a_.jcc(CE, due);
    a_.mov32(mem(R12, kVmTicks), RDX);
    finish();
    // It may run code: every live value goes to its slot first.
    a_.bind(due);
    frame_ = before;
    std::vector<unsigned> all;
    for (unsigned r = 0; r < nregs; ++r)
        if (ssa::bitTest(tb.liveIn, r))
            all.push_back(r);
    ssaAddHeld(ssa_->blocks[from].last, all);
    ssaSync(all, tb.liveIn, std::vector<std::uint8_t>(nregs, 0));
    ssaSaveRegs();
    a_.mov(RDI, R12);
    a_.call(tick_);
    ssaRestoreRegs();
    a_.test32(RAX, RAX);
    a_.jcc(CNE, exception(ssa_->blocks[from].last));
    finish();
}

/// A conditional jump the interpreter decides (one step of it): what the jump reads in the frame, every live value safe.
void Baseline::ssaStepJump(std::uint32_t b, std::uint32_t i)
{
    const ssa::Block& bl = ssa_->blocks[b];
    if (bl.succs.size() < 2) {
        // A guard whose other way is not in this code: there is no edge for a taken jump, so the code leaves here.
        a_.jmp(ssaExit(i));
        return;
    }
    const opt::Effects& e = ssa_->eff[i];
    std::vector<unsigned> reads(e.rd.begin(), e.rd.end());
    ssaAddHeld(i, reads);
    ssaSync(reads, bl.liveOut, std::vector<std::uint8_t>(code_->nregs, 0));
    if (ssaFailed_)
        return;
    const Ins& in = code_->code[i];
    Label decided;
    if (in.opcode() >= Op::JLt && in.opcode() <= Op::JNotGeI) {
        // Two values that are no objects, as the step would compare them (nothing runs or is collected). Undefined, an
        // argument not given, against what is no cell: no number is less or greater.
        Label other, notA;
        const bool imm = in.opcode() >= Op::JLtI, strict = in.opcode() == Op::JStrictEq || in.opcode() == Op::JStrictNe;
        a_.mov(RSI, R(in.a));
        if (imm)
            a_.movImm(RDX, JSValue::int32(std::int16_t(in.b)).bits);
        else
            a_.mov(RDX, R(in.b));
        if (!strict) {
            // Two numbers, whatever kinds they have been here before.
            Label taken, fall, notNumbers;
            const Relation rel = relationOf(in.opcode());
            if (big_ && !imm) {
                Label otherKinds, larger;
                a_.mov(RAX, RSI);
                a_.mov(RCX, RDX);
                needBigInts(otherKinds);
                bigOrder(in.opcode(), taken, fall, larger);
                a_.bind(otherKinds);
                a_.bind(larger);
                a_.mov(RSI, R(in.a));
                a_.mov(RDX, R(in.b));
            }
            unboxDouble(0, RSI, RAX, &notNumbers);
            unboxDouble(1, RDX, RAX, &notNumbers);
            a_.ucomisd(rel.swap ? 1 : 0, rel.swap ? 0 : 1);
            a_.jcc(rel.dc, taken);
            a_.bind(fall);
            a_.movImm(RAX, std::uint64_t(kStepFall));
            a_.jmp(decided);
            a_.bind(taken);
            a_.movImm(RAX, std::uint64_t(kStepJump));
            a_.jmp(decided);
            a_.bind(notNumbers);
            a_.movImm(RAX, std::uint64_t(in.opcode() >= Op::JNotLt && in.opcode() <= Op::JNotGe ? kStepJump
                                         : in.opcode() >= Op::JNotLtI                            ? kStepJump
                                                                                                 : kStepFall));
            a_.cmpI(RSI, std::int32_t(kUndefined));
            a_.jcc(CNE, notA);
            a_.test(RDX, R15);
            a_.jcc(CNE, decided);
            a_.bind(notA);
            if (!imm) {
                a_.cmpI(RDX, std::int32_t(kUndefined));
                a_.jcc(CNE, other);
                a_.test(RSI, R15);
                a_.jcc(CNE, decided);
                a_.bind(other);
            }
        }
        const std::vector<int> keep = ssaLiveRegs();
        ssaSaveRegs(keep);
        a_.mov(RDI, R12);
        a_.movImm(RCX, std::uint64_t(in.opcode()));
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmSsaCompareJump));
        a_.callC(RAX);
        ssaRestoreRegs(keep);
        a_.test(RAX, RAX);
        a_.jcc(CNE, decided);
    } else if (in.opcode() == Op::JTrue || in.opcode() == Op::JFalse) {
        // A value that is no boolean: its truth here, as the baseline code takes it.
        Label yes, no;
        const bool onTrue = in.opcode() == Op::JTrue;
        a_.mov(RAX, R(in.a));
        truth(RAX, yes, no);
        a_.bind(yes);
        a_.movImm(RAX, std::uint64_t(onTrue ? kStepJump : kStepFall));
        a_.jmp(decided);
        a_.bind(no);
        a_.movImm(RAX, std::uint64_t(onTrue ? kStepFall : kStepJump));
    } else if (in.opcode() == Op::ForInHas) {
        // The object's shape as `KeysOf` found it: every key is still there (else the step looks).
        Label step;
        a_.mov(RCX, R(in.b + 1u));
        a_.cmpI(RCX, std::int32_t(kUndefined));
        a_.jcc(CE, step);
        a_.mov(RAX, R(in.b));
        a_.mov32(RAX, mem(RAX, 0));
        a_.or_(RAX, R14);
        a_.cmp(RAX, RCX);
        a_.jcc(CNE, step);
        a_.movImm(RAX, std::uint64_t(kStepFall));
        a_.jmp(decided);
        a_.bind(step);
    }
    if (in.opcode() != Op::JTrue && in.opcode() != Op::JFalse)
        callStep(i);
    a_.bind(decided);
    ssaKeepsDrop(usePos_[i] + 1);
    const std::vector<std::uint32_t> after = frame_;
    Label notTaken, fall;
    a_.cmpI(RAX, std::int32_t(kStepJump));
    a_.jcc(CNE, notTaken);
    ssaEdge(b, bl.succs[1]);
    a_.bind(notTaken);
    frame_ = after;
    a_.cmpI(RAX, std::int32_t(kStepFall));
    a_.jcc(CNE, tail_);
    ssaEdge(b, bl.succs[0]);
}

/// The frame state at the start of block `b`, from the edges into it.
void Baseline::ssaEnterBlock(std::uint32_t b)
{
    const ssa::Block& bl = ssa_->blocks[b];
    const unsigned nregs = code_->nregs;
    name_ = bl.nameIn;
    std::vector<std::uint32_t> st(nregs, ssa::kNone);
    const std::vector<EdgeState>& ins = edgeIn_[b];
    if (!ins.empty()) {
        for (unsigned r = 0; r < nregs; ++r) {
            std::uint32_t v = ins[0].frame[r];
            for (const EdgeState& es : ins)
                if (es.frame[r] != v)
                    v = ssa::kNone;
            st[r] = v;
        }
        // A phi whose every input is in the register's slot on its edge: the slot holds the phi.
        std::vector<std::uint32_t> fwd;
        for (std::size_t k = 0; k < bl.preds.size(); ++k)
            if (bl.preds[k] < b)
                fwd.push_back(std::uint32_t(k));
        if (fwd.size() == ins.size() && !bl.loopHeader)
            for (std::uint32_t p : bl.phis) {
                const ssa::Value& pv = ssa_->values[p];
                bool all = true;
                for (std::size_t e = 0; e < ins.size() && all; ++e)
                    all = ins[e].frame[pv.reg] == pv.in[fwd[e]];
                if (all)
                    st[pv.reg] = p;
            }
    }
    if (bl.loopHeader) {
        for (unsigned r = 0; r < nregs; ++r)
            if (ssa::bitTest(ssa_->loopWrites[b], r) || bl.nameIn[r] == ssa::kNone || st[r] != bl.nameIn[r])
                st[r] = ssa::kNone;
        headerFrame_[b] = st;
    }
    frame_ = std::move(st);
}

Tier2Code* Baseline::compileSsa(ssa::Graph& g, Tier1Code* base)
{
    ssa_ = &g;
    base_ = base;
    ssaCtor_ = ssa::constructs(*code_);
    offsets_.assign(n_ + 1, ~0u);
    // (Where a read that has left its code counts its misses, `ssaColdRead`: made whole now, the code has its addresses.)
    if (code_->callProf.empty())
        for (std::uint32_t i = 0; i < n_ && code_->callProf.empty(); i += length(i))
            if (code_->code[i].opcode() == Op::GetProp && i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed))
                code_->callProf.assign(code_->code.size(), 0);
    if (n_ <= kPoolCode)
        a_.usePool();
    auto fail = [&]() -> Tier2Code* {
        for (ValidityCell* v : validities_)
            vm_.releaseValidity(v);
        for (JSValue v : held_)
            vm::release(v);
        validities_.clear();
        held_.clear();
        return nullptr;
    };
    const unsigned nregs = code_->nregs;
    const std::uint32_t nb = std::uint32_t(g.blocks.size());

    auto initValues = [&]() {
        // ---- what each value is: a constant, or a slot ----
        sval_.assign(g.values.size(), SVal{});
        for (unsigned r = firstLocal(); r < nregs; ++r) {
            sval_[r].isConst = true;  // a register no instruction has written yet is undefined
            sval_[r].bits = kUndefined;
        }
        for (std::uint32_t v = nregs; v < g.values.size(); ++v) {
            const ssa::Value& sv = g.values[v];
            if (sv.kind != ssa::Value::Def)
                continue;
            const Ins& in = code_->code[sv.at];
            std::uint64_t bits = 0;
            bool k = true;
            switch (in.opcode()) {
            case Op::LoadUndef: bits = kUndefined; break;
            case Op::LoadNull: bits = kNull; break;
            case Op::LoadTrue: bits = kTrue; break;
            case Op::LoadFalse: bits = kFalse; break;
            case Op::LoadHole: bits = kHole; break;
            case Op::LoadUninit: bits = kUninit; break;
            case Op::LoadInt: bits = kNumberTag | std::uint32_t(std::int32_t(in.imm())); break;
            case Op::LoadK: bits = code_->consts[in.kIndex()].bits; break;  // the block holds it as long as this code
            case Op::GetGlobal: k = ssaGlobalConst(sv.at, &bits); break;
            case Op::GetProp: k = ssaMethodConst(sv.at, &bits) || ssaAbsentConst(g, sv.at, &bits); break;
            case Op::GetUpval: k = ssaUpvalConst(sv.at, &bits); break;
            case Op::GetBox: k = ssaUpvalConst(sv.at, &bits); break;
            case Op::TypeOf:
                k = ssaTypeofNumber(sv.at);
                if (k) {
                    const JSValue name = vm_.typeofName(3);  // kept by the VM for its life
                    bits = name.bits;
                    vm::release(name);
                }
                break;
            default: k = false; break;
            }
            sval_[v].isConst = k;
            sval_[v].bits = bits;
        }
        vDef_.assign(g.values.size(), 0);
        vTame_.assign(g.values.size(), 0);
        numOn_.clear();
        typedKind_.assign(g.values.size(), 0xFF);
        for (std::uint32_t v = 0; v < g.values.size(); ++v)
            if (sval_[v].isConst) {
                const JSValue k = JSValue::raw(sval_[v].bits);
                vDef_[v] = k.isInt32() ? std::uint8_t(kVInt | kVNotCell) : k.isBool() ? std::uint8_t(kVBool | kVNotCell)
                           : !k.isCell()  ? kVNotCell
                           : !isObject(k) ? std::uint8_t(0)
                           : asObject(k)->h.cls == std::uint8_t(ObjClass::Array) ? std::uint8_t(kVObj | kVArray)
                           : asObject(k)->h.cls == std::uint8_t(ObjClass::TypedArray) ? std::uint8_t(kVObj | kVTyped)
                                                                        : std::uint8_t(kVObj);
                if (vDef_[v] & kVTyped)
                    typedKind_[v] = std::uint8_t(static_cast<JSTypedArray*>(asObject(k))->kind);
            }
        vKnown_ = vDef_;
        vShape_.assign(g.values.size(), 0);
        touched_.clear();
    };
    std::vector<std::vector<ssa::Bits>> liveAfter(nb);
    for (std::uint32_t b = 1; b < nb; ++b)
        if (g.blocks[b].reached)
            liveAfter[b] = g.liveAfter(*code_, b);
    elim_.assign(n_, 0);
    typeofTaken_.assign(n_, 0);
    ssaWay_.assign(nb, -1);
    ssaGuessed_.assign(nb, 0);
    virt_.clear();
    virtObjs_.clear();
    virtOf_.clear();
    virtFeeds_.clear();
    virtRead_ = false;
    initValues();
    // Tests decided now (`ssaDecide`): the graph again without the ways they do not take, so that nothing is planned for
    // code that never runs. One round may decide more (a join with one way in is that way's value).
    for (int round = 0; round < 3 && ssaOn_ >= 2 && ssaDecide(g); ++round) {
        g = ssa::build(*code_, &ssaWay_, &ssaGuessed_);
        if (!g.ok || g.blocks.size() != nb)
            return fail();
        for (std::uint32_t b = 1; b < nb; ++b)
            liveAfter[b] = g.blocks[b].reached ? g.liveAfter(*code_, b) : std::vector<ssa::Bits>{};
        initValues();
    }
    if (!ssaPlan(liveAfter))
        return fail();
    lirGone_.assign(n_, 0);
    lirChecked_.assign(n_, 0);
    if (ssaOn_ >= 2) {
        lirPlan(g);
        const std::vector<std::uint8_t> before = native_;
        if (ssaLoadElim(g)) {
            // Planned again with the reads gone. What was done in place and is not now could change what they read: without.
            initValues();
            bool ok = ssaPlan(liveAfter);
            for (std::uint32_t i = 0; i < n_ && ok; ++i)
                ok = !before[i] || native_[i];
            if (!ok) {
                g = ssa::build(*code_, &ssaWay_, &ssaGuessed_);
                elim_.assign(n_, 0);
                lirGone_.assign(n_, 0);
                lirChecked_.assign(n_, 0);
                initValues();
                if (!ssaPlan(liveAfter))
                    return fail();
            }
        }
        if (ssaPlanVirtual(g, liveAfter)) {
            // Planned again: the objects never made have no place, what they hold lives as long as they do.
            initValues();
            if (!ssaPlan(liveAfter))
                return fail();
        }
        if (ssaPlanLoopVirtual(g)) {
            initValues();
            if (!ssaPlan(liveAfter))
                return fail();
        }
        if (ssaPlanVirtualClosures(g, liveAfter)) {
            initValues();
            if (!ssaPlan(liveAfter))
                return fail();
        }
    }

#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    if (std::getenv("SSA_DUMP")) {
        for (std::uint32_t b = 0; b < nb; ++b) {
            const ssa::Block& bl = g.blocks[b];
            if (!bl.reached)
                continue;
            std::fprintf(stderr, "B%u [%u,%u)%s preds", b, bl.start, bl.end, bl.loopHeader ? " loop" : "");
            for (std::uint32_t p : bl.preds)
                std::fprintf(stderr, " B%u", p);
            std::fprintf(stderr, " succs");
            for (std::uint32_t p : bl.succs)
                std::fprintf(stderr, " B%u", p);
            std::fprintf(stderr, "\n  in:");
            for (unsigned r = 0; r < nregs; ++r)
                if (bl.nameIn[r] != ssa::kNone)
                    std::fprintf(stderr, " r%u=v%u", r, bl.nameIn[r]);
            std::fprintf(stderr, "\n");
            for (std::uint32_t p : bl.phis) {
                std::fprintf(stderr, "  v%u = phi r%u slot %d:", p, unsigned(g.values[p].reg), sval_[p].slot);
                for (std::uint32_t in : g.values[p].in)
                    std::fprintf(stderr, " v%u", in);
                std::fprintf(stderr, "\n");
            }
        }
        for (std::uint32_t v = 0; v < g.values.size(); ++v)
            if (sval_[v].slot >= 0)
                std::fprintf(stderr, "  v%u kind %d r%u at %u slot %d\n", v, int(g.values[v].kind), unsigned(g.values[v].reg),
                             g.values[v].at, sval_[v].slot);
    }
#endif
    // ---- code ----
    blockLabel_.assign(nb, Label{});
    edgeIn_.assign(nb, {});
    keepNext_ = 0;
    keepOn_.clear();
    headerFrame_.assign(nb, {});
    headerFacts_.assign(nb, {});
    limitNeed_ = 0;
    for (std::uint32_t i = 0; i < n_; i += length(i))
        if (CodeBlock* C = ssaDirectCallee(i))
            limitNeed_ = std::max(limitNeed_, code_->code[i].b + 1u + C->nregs + 1u);
    if (limitNeed_) {
        // (The baseline code checks at each call, and makes the stack overflow error.)
        Label toBase, in;
        ssaEntryLimits(RDI, RSI, Asm::kEnterBytes + 8 + spill_, toBase);
        a_.jmp(in);
        a_.bind(toBase);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(base_->rx));
        a_.jmp(RAX);
        a_.bind(in);
    }
    a_.enter(RBX, R13, 8 + spill_);
    ssaKeptSave();
    a_.mov(R13, RSI);
    a_.mov(RBX, RDI);
    auto entryValue = [&](unsigned r) {
        if (sval_[r].reg >= 0) {
            a_.mov(Reg(sval_[r].reg), R(r));
        } else {
            a_.mov(RAX, R(r));
            storeTagged(r, RAX);
        }
    };
    // A deferred frame has a second way in, from a direct call of optimized code (`ssaDirectCall`): `this` in rax and the
    // first two arguments in rcx and rdx, each also in its frame slot. A value read from the slot would wait for the
    // caller's store. That way in falls through to the code; this one jumps over it.
    std::uint32_t argsAt = 0;
    Label argsToBase;
    if (def_) {
        Label common;
        for (unsigned r = 0; r < 3 && r < nregs; ++r)
            if (ssa::bitTest(g.blocks[1].liveIn, r) && hasLoc(r))
                entryValue(r);
        a_.jmp(common);
        argsAt = std::uint32_t(a_.here());
        a_.enter(RBX, R13, 8 + spill_);
        ssaKeptSave();
        a_.mov(R13, RSI);
        a_.mov(RBX, RDI);
        static constexpr Reg kArgs[3] = {RAX, RCX, RDX};
        for (unsigned r = 0; r < 3 && r < nregs; ++r)
            if (ssa::bitTest(g.blocks[1].liveIn, r) && hasLoc(r))
                storeTagged(r, kArgs[r]);
        if (limitNeed_)
            ssaEntryLimits(RBX, R13, 0, argsToBase);
        a_.bind(common);
    }
    for (unsigned r = def_ ? 3 : 0; r < nregs; ++r)
        if (ssa::bitTest(g.blocks[1].liveIn, r) && hasLoc(r))
            entryValue(r);
    {
        std::vector<std::uint32_t> st(nregs);
        for (unsigned r = 0; r < nregs; ++r)
            st[r] = r;  // the slots hold the entry values
        name_ = st;
        if (def_)
            for (unsigned r = firstLocal(); r < nregs; ++r)
                st[r] = ssa::kNone;  // anything
        frame_ = st;
        liveBefore_ = g.blocks[1].liveIn;
        ssaResetFacts();
        if (g.blocks[1].loopHeader)
            ssaLoopGuards(0, 1);
        edgeIn_[1].push_back(EdgeState{st, ssaFacts()});
        ssaEdgeMoves(0, 1);
        ssaLoadLoopCache(1);
    }
    std::uint32_t lastBlock = 0;  // the block whose code came last, and whether the epoch had been checked at its end
    bool epochAtEnd = false;
    for (std::uint32_t b = 1; b < nb && !ssaFailed_; ++b) {
        epochAtEnd = lastBlock == b - 1 && epochSeen_;
        const ssa::Block& bl = g.blocks[b];
        if (!bl.reached)
            continue;
        if (b != 1 && !bl.loopHeader && edgeIn_[b].empty()) {
            // No way leads here (the block before left the code, or its test was known when its code was made): no code,
            // and nothing of it for the blocks it leads to.
            if (b == cacheEnd_)
                numOn_.clear();
            if (b == cacheEnd_ && !cacheSaved_.empty()) {
                for (const auto& [v, r] : cacheSaved_)
                    sval_[v].reg = r;
                cacheSaved_.clear();
                cacheEnd_ = 0;
            }
            continue;
        }
        // A loop's head with the place for the interrupt jump (`patchSite`): what puts that place in one aligned word goes
        // before the head, so that the way round the loop does not run it.
        if (bl.loopHeader && loopAlign_)
            a_.alignCode(loopAlign_);
        if (bl.loopHeader && ssaPollAtHead())
            a_.padForPatchSite();
        // (The place of an epoch check is not this block's: other ways lead here.)
        if (!epochSites_.empty() && epochSites_.back().first == a_.here())
            a_.nop();
        a_.bind(blockLabel_[b]);
        iterFacts_.clear();
        if (!loopCache_[b].empty()) {
            // From here to the loop's last block, these values are in their loop registers.
            for (const auto& [v, r] : loopCache_[b]) {
                cacheSaved_.emplace_back(v, sval_[v].reg);
                sval_[v].reg = std::int8_t(r);
            }
            cacheEnd_ = loopLast_[b];
        }
        if (!ssaLoopNums_[b].empty()) {
            numOn_ = ssaLoopNums_[b];
            cacheEnd_ = loopLast_[b];
        }
        epochSeen_ = false;
        ssaEnterBlock(b);
        ssaResetFacts();
        // (In a loop that checked the epoch on the way in, nothing in it moves it.)
        // (A block only the one before leads to, straight from its end: what was checked there holds.)
        epochSeen_ = ssaEpochKnownAt(bl.start) ||
                     (epochAtEnd && !bl.loopHeader && bl.preds.size() == 1 && bl.preds[0] == lastBlock);
        {
            // What every edge in knows (a loop's head: not the shapes, which its body may change, unless it changes none:
            // then those of values made before the loop hold all through it).
            const bool keepShapes = bl.loopHeader && !code_->tries.loopShapesVary && ssaLoopKeepsShapes(b, true);
            auto madeBefore = [&](std::uint32_t v) {
                const ssa::Value& sv = g.values[v];
                return sv.kind == ssa::Value::Entry ||
                       (sv.kind == ssa::Value::Def && (sv.at < bl.start || sv.at >= bl.loopEnd)) ||
                       (sv.kind == ssa::Value::Phi && (g.blocks[sv.at].start < bl.start || g.blocks[sv.at].start >= bl.loopEnd));
            };
            const std::vector<EdgeState>& ins = edgeIn_[b];
            if (!ins.empty())
                for (const Fact& f : ins[0].facts) {
                    std::uint8_t bits = f.bits;
                    std::uint32_t shape = !bl.loopHeader || (keepShapes && madeBefore(f.v)) ? f.shape : 0;
                    for (std::size_t e = 1; e < ins.size() && (bits || shape); ++e) {
                        auto it = std::lower_bound(ins[e].facts.begin(), ins[e].facts.end(), f.v,
                                                   [](const Fact& x, std::uint32_t v) { return x.v < v; });
                        if (it == ins[e].facts.end() || it->v != f.v) {
                            bits = 0;
                            shape = 0;
                        } else {
                            bits &= it->bits;
                            if (it->shape != shape)
                                shape = 0;
                        }
                    }
                    if (bl.loopHeader && (bits & kVKinds)) {
                        // The kind of an array holds through a loop only when the loop checks it (`LoopGuards::kinds`).
                        const std::vector<KindGuard> gs = ssaKindGuardsAt(bl.start);
                        if (std::find(gs.begin(), gs.end(), KindGuard{f.v, std::uint8_t(bits & kVKinds)}) == gs.end())
                            bits &= std::uint8_t(~kVKinds);
                    }
                    if (bits || shape)
                        ssaKnow(f.v, bits, shape);
                }
            if (bl.loopHeader && keepShapes)
                for (std::uint32_t p : bl.phis) {
                    // A phi of objects made in place in the loop, of one shape, and of one of that shape from before it:
                    // of that shape (nothing in the loop changes one).
                    if (vShape_[p] || sval_[p].isConst)
                        continue;
                    std::uint32_t shape = 0;
                    bool same = true;
                    for (std::size_t k = 0; k < bl.preds.size() && same; ++k) {
                        const std::uint32_t in = g.values[p].in[k];
                        std::uint32_t sk = 0;
                        if (in == p) {
                            continue;
                        } else if (g.blocks[bl.preds[k]].start < bl.start) {
                            sk = in < vShape_.size() ? vShape_[in] : 0;
                        } else if (g.values[in].kind == ssa::Value::Def && g.values[in].at < n_ &&
                                   code_->code[g.values[in].at].opcode() == Op::New && native_[g.values[in].at] &&
                                   g.values[in].at >= bl.start && g.values[in].at < bl.loopEnd) {
                            SsaNew np;
                            if (ssaNewPlan(g.values[in].at, &np))
                                sk = np.shape;
                        }
                        same = sk && (!shape || sk == shape);
                        shape = sk;
                    }
                    if (same && shape)
                        ssaKnow(p, kVObj, shape);
                }
            if (bl.loopHeader)
                headerFacts_[b] = ssaFacts();
        }
        if (bl.loopHeader && ssaPollAtHead()) {
            // The host has no interrupt handler: no look at its flag. When it sets one, a jump is written over this place
            // (`VM::interruptArmed`): out to the baseline code at the loop's head, which counts down to the handler, and
            // this code makes way for code that looks (exit kind 7).
            ssaExits_.push_back(SsaExit{bl.start, name_, frame_, bl.liveIn, Label{}});
            ssaExits_.back().kind = 7;
            pollSites_.emplace_back(a_.patchSite(), &ssaExits_.back().label);
        }
        std::size_t k = 0;
        bool ended = false;
        for (std::uint32_t i = bl.start; i < bl.end && !ssaFailed_; i = opt::nextOf(*code_, i), ++k) {
            const Ins& in = code_->code[i];
            const Op op = in.opcode();
            offsets_[i] = std::uint32_t(a_.here());
            curIns_ = i;
            exitAt_ = -1;
            curLiveAfter_ = liveAfter[b][k];
            ssaKeepsAt(usePos_[i]);
            {
                const opt::Effects& e = ssa_->eff[i];
                liveBefore_ = liveAfter[b][k];
                for (std::uint16_t r : e.wr)
                    ssa::bitClear(liveBefore_, r);
                for (std::uint16_t r : e.rd)
                    ssa::bitSet(liveBefore_, r);
                for (std::uint16_t r : g.held(i))
                    ssa::bitSet(liveBefore_, r);
            }
            if (opt::jumpTarget(*code_, i) >= 0) {
                if (op == Op::Jmp || ssaWay_[b] >= 0) {  // (a test decided before: its one way is the block's one way out)
                    if (op == Op::JNotArrayIter)
                        ssaEpochCheck(i);
                    if (op == Op::JNotPairs) {
                        // (Only the one way so far, `ssaDecide`: the other leaves the code.)
                        Label no;
                        ssaPairsTest(i, ssaWay_[b] ? no : ssaExit(i));
                        if (ssaWay_[b])
                            a_.jmp(ssaExit(i));
                        a_.bind(no);
                    }
                    ssaEdge(b, bl.succs[0], true);
                }
                else if (!native_[i])
                    ssaStepJump(b, i);
                else if (!ssaBranch(b, i))
                    a_.jmp(ssaExit(i));
                ended = true;
                break;
            }
            if (!iterFacts_.empty() && op != Op::Mov && op != Op::IterNext && op != Op::IterClose && op != Op::Nop)
                iterFacts_.clear();  // (anything else may change the array, or is another block's)
            if (elim_[i]) {
                name_[in.a] = g.defBase[i];
                continue;
            }
            if ((op == Op::NewBox || op == Op::Closure) && g.defBase[i] < virt_.size() && virt_[g.defBase[i]]) {
                // A function never made, or the box of one of its variables (`ssaPlanVirtualClosures`): an exit makes it.
                name_[in.a] = g.defBase[i];
                continue;
            }
            switch (op) {
            case Op::GetProp:
                if (!native_[i]) {
                    const std::uint16_t c = i + 1 < n_ && code_->code[i + 1].opcode() == Op::Cache ? code_->code[i + 1].a
                                                                                                   : kNoCache;
                    if (ssaOn_ >= 2 && c != kNoCache && code_->caches[c].shape == 0 &&
                        !(i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed)))
                        ssaImmature(i);
                    ssaGeneric(i, liveAfter[b][k]);
                } else if (ssaLengthSite(i)) {
                    ssaLength(i);
                } else if (const std::int32_t at = ssaStringProtoIndex(i); at >= 0) {
                    ssaStringProtoRead(i, std::uint32_t(at));
                } else if (!ssaGetProp(i))
                    a_.jmp(ssaExit(i));
                break;
            case Op::PutProp: case Op::InitProp:
                if (op == Op::InitProp && name_[in.a] < virt_.size() && virt_[name_[in.a]]) {
                    // Into a literal never made (`ssaPlanVirtual`): an exit makes it with what was stored.
                    ssaKnow(name_[in.a], kVObj, code_->caches[code_->code[i + 1].a].next);
                    break;
                }
                if (!native_[i])
                    ssaGeneric(i, liveAfter[b][k]);
                else if (ssaAddFast(i))
                    ssaPutAdd(i);
                else if (!ssaPutProp(i, liveAfter[b][k]))
                    a_.jmp(ssaExit(i));
                break;
            case Op::TypeOf:
                if (sval_[g.defBase[i]].isConst) {
                    ssaTypeofGuard(i);
                    name_[in.a] = g.defBase[i];
                } else if (!native_[i]) {
                    ssaGeneric(i, liveAfter[b][k]);
                } else {
                    ssaTypeOf(i);
                }
                break;
            case Op::GetUpval: case Op::GetBox: case Op::PutUpval: case Op::PutBox: case Op::FnBox: case Op::ToNumeric: case Op::Not:
            case Op::ProxyPart: case Op::TrapResult: case Op::ReflectRead: case Op::AwaitVal:
                if ((op == Op::GetUpval || op == Op::GetBox) && sval_[g.defBase[i]].isConst) {
                    ssaEpochCheck(i);
                    name_[in.a] = g.defBase[i];
                } else if (!native_[i])
                    ssaGeneric(i, liveAfter[b][k]);
                else if (!ssaSmall(i, liveAfter[b][k]))
                    a_.jmp(ssaExit(i));
                break;
            case Op::GenAt: case Op::GenGet: case Op::GenPut: case Op::GenRun: case Op::GenStop: case Op::GenRaw: case Op::GenEnd: case Op::GenFn:
                if (!native_[i])
                    ssaGeneric(i, liveAfter[b][k]);
                else
                    ssaGenOp(i);
                break;
            case Op::GenStart: case Op::Yield: case Op::Await: case Op::YieldDelegate: {
                // The generator stops in the baseline code, which enters the block after this one when it is resumed. The
                // way there from here never runs: it says what holds there, with every register in the frame and nothing known.
                a_.jmp(ssaGoOn(i));
                const opt::Effects& e = ssa_->eff[i];
                for (std::size_t w = 0; w < e.wr.size(); ++w)
                    name_[e.wr[w]] = g.defBase[i] + std::uint32_t(w);
                for (unsigned r = 0; r < nregs; ++r)
                    frame_[r] = ssa::bitTest(liveAfter[b][k], r) ? name_[r] : ssa::kNone;
                ssaResetFacts();
                epochSeen_ = false;
                break;
            }
            case Op::AsyncRet:
                if (native_[i])
                    ssaAsyncRet(i);
                else
                    ssaGeneric(i, liveAfter[b][k]);
                break;
            case Op::AsyncEnter: {
                Label& ask = coldLabels_.emplace_back();
                Label& on = coldLabels_.emplace_back();
                a_.lea(RAX, mem(R13, -std::int32_t(sizeof(Frame))));
                a_.cmp(RAX, mem(R12, kVmJobFrame));
                a_.jcc(CE, ask);
                a_.bind(on);
                const std::vector<int> keep = ssaLiveRegs();
                ssaStubs_.push_back([this, keep, &ask, &on] {
                    a_.bind(ask);
                    ssaSaveRegs(keep);
                    a_.mov(RDI, R12);
                    a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&jitAsyncEnter));
                    a_.callC(RAX);
                    ssaRestoreRegs(keep);
                    a_.jmp(on);
                });
                break;
            }
            case Op::AsyncLeave: asyncLeft(); break;
            case Op::IterPair:
                ssaIterPair(i);
                break;
            case Op::IterInit: case Op::IterNext: case Op::IterClose:
                if (!native_[i])
                    ssaGeneric(i, liveAfter[b][k]);
                else
                    ssaIter(i);
                break;
            case Op::GetElem:
                if (!native_[i])
                    ssaGeneric(i, liveAfter[b][k]);
                else if (ssaPrivateSite(i))
                    ssaPrivateRead(i);
                else if (ssaStringSite(i))
                    ssaStringRead(i);
                else if (!ssaGetElem(i))
                    a_.jmp(ssaExit(i));
                break;
            case Op::PutElem:
                if (!native_[i])
                    ssaGeneric(i, liveAfter[b][k]);
                else if (!ssaPutElem(i, liveAfter[b][k]))
                    a_.jmp(ssaExit(i));
                break;
            case Op::GetGlobal:
                if (!native_[i])
                    ssaGeneric(i, liveAfter[b][k]);
                else if (!ssaGetGlobal(i))
                    a_.jmp(ssaExit(i));
                break;
            case Op::ArrayPush:
                if (!native_[i])
                    ssaGeneric(i, liveAfter[b][k]);
                else
                    ssaArrayPush(i);
                break;
            case Op::InstanceOf:
                if (JSObject* want = native_[i] ? ssaInstanceProto(i) : nullptr; native_[i] && (want || !vm_.hasInstanceSeen))
                    ssaInstanceOf(i, want);
                else if (native_[i])
                    a_.jmp(ssaExit(i));
                else
                    ssaGeneric(i, liveAfter[b][k]);
                break;
            case Op::Eq: case Op::Ne: case Op::StrictEq: case Op::StrictNe:
                if (!native_[i])
                    ssaGeneric(i, liveAfter[b][k]);
                else if (!ssaEquals(i))
                    a_.jmp(ssaExit(i));
                break;
            case Op::Ret:
                ssaRet(i);
                ended = true;
                break;
            case Op::Call:
                if (!native_[i]) {
                    ssaGeneric(i, liveAfter[b][k]);
                } else if (JSFunction* f = mathOf_[i]) {
                    ssaMathCall(i, f);
                } else if (JSFunction* view = viewOf_[i]) {
                    if (ssaPromiseSite(i))
                        ssaPromiseCall(i, view, liveAfter[b][k]);
                    else
                        ssaViewCall(i, view);
                } else if (JSFunction* pp = pushOf_[i]) {
                    ssaArrayCall(i, pp, liveAfter[b][k]);
                } else if (i < subEqOf_.size() && subEqOf_[i]) {
                    ssaSubEq(i, ssaSubEqCallee(i));
                } else if (JSFunction* charCode = ssaCharCodeCallee(i)) {
                    ssaCharCode(i, charCode);
                } else if (JSFunction* test = ssaStrTestCallee(i); test && ssaStrTestConst(i)) {
                    ssaStrTest(i, test);
                } else if (JSFunction* leaf = leafOf_[i]) {
                    ssaLeafCall(i, leaf);
                } else {
                    ssaGeneric(i, liveAfter[b][k]);
                }
                break;
            case Op::In:
                if (!native_[i])
                    ssaGeneric(i, liveAfter[b][k]);
                else
                    ssaIn(i);
                break;
            case Op::CheckInit:
                if (!native_[i]) {
                    ssaGeneric(i, liveAfter[b][k]);
                } else {
                    // A binding read before its declaration ran: the interpreter throws.
                    const std::uint32_t v = name_[in.a];
                    if (sval_[v].isConst ? JSValue::raw(sval_[v].bits).bits == kUninit
                                         : sval_[v].rep == kRepTagged && !(vKnown_[v] & (kVInt | kVBool | kVObj))) {
                        Label& bad = ssaExit(i);
                        if (sval_[v].isConst) {
                            a_.jmp(bad);
                        } else {
                            loadValue(v, RAX);
                            a_.cmpI(RAX, std::int32_t(kUninit));
                            a_.jcc(CE, bad);
                        }
                    }
                }
                break;
            case Op::CheckObject:
                if (!native_[i]) {
                    ssaGeneric(i, liveAfter[b][k]);
                } else if (const std::uint32_t v = name_[in.a]; !ssaMadeObject(g, v)) {
                    loadValue(v, RAX);
                    needObjV(v, RAX, ssaExit(i));
                }
                break;
            case Op::NewThis:
                if (!native_[i])
                    ssaGeneric(i, liveAfter[b][k]);
                else if (!ssaNew(i, liveAfter[b][k]))
                    a_.jmp(ssaExit(i));
                break;
            case Op::NewObject:
                if (const std::uint32_t d = g.defBase[i]; d < virt_.size() && virt_[d]) {
                    // A literal never made (`ssaPlanVirtual`): what reads it reads what was stored; an exit makes it.
                    name_[in.a] = d;
                    vDef_[d] = vKnown_[d] = kVObj;
                    ssaKnow(d, kVObj, vm_.rootShapeFor(vm_.protos.object, std::uint8_t(in.b))->id);
                } else {
                    ssaGeneric(i, liveAfter[b][k]);
                }
                break;
            case Op::New:
                if (!native_[i])
                    ssaGeneric(i, liveAfter[b][k]);
                else if (!ssaNewArrayPlan(i).isUndefined())
                    ssaNewArray(i, liveAfter[b][k]);
                else if (!ssaNew(i, liveAfter[b][k]))
                    a_.jmp(ssaExit(i));
                break;
            case Op::AddI: case Op::SubI: case Op::Inc: case Op::Dec: case Op::BitAndI: case Op::BitOrI: case Op::BitXorI:
            case Op::ShlI: case Op::ShrI: case Op::Add: case Op::Sub: case Op::Mul: case Op::BitAnd: case Op::BitOr:
            case Op::BitXor: case Op::Lt: case Op::Le: case Op::Gt: case Op::Ge: case Op::Div: case Op::MulI: case Op::ModI:
            case Op::Mod: case Op::Neg: case Op::BitNot: case Op::Shl: case Op::Shr: case Op::UShr: case Op::UShrI: case Op::Exp:
                if (!native_[i]) {
                    // A sum, difference or product that had not run when the code was made (nothing noted) and whose
                    // operands say nothing either: the template for now; after it has run a while the code makes way
                    // for a compile that knows it (as a property read with an empty cache does).
                    // (Not when code is compiled almost at once, `tier2Threshold` of a test mode: nothing has run then.)
                    if (ssaOn_ >= 2 && vm_.tier2Threshold >= 100 && code_->tier2Matured < 4 && i < code_->prof.size() &&
                        code_->prof[i] == 0 &&
                        (op == Op::Add || op == Op::Sub || op == Op::Mul || op == Op::Div || op == Op::AddI || op == Op::SubI ||
                         op == Op::MulI))
                        ssaImmature(i);
                    ssaGeneric(i, liveAfter[b][k]);
                } else if (!(dblArith_[i] ? ssaArithF64(i) : ssaArith(i)))
                    a_.jmp(ssaExit(i));
                break;
            case Op::Nop:
                break;
            case Op::Mov:
                name_[in.a] = name_[in.b];
                break;
            case Op::LoadUndef: case Op::LoadNull: case Op::LoadTrue: case Op::LoadFalse: case Op::LoadHole:
            case Op::LoadUninit: case Op::LoadInt: case Op::LoadK:
                name_[in.a] = g.defBase[i];
                break;
            default:
                ssaGeneric(i, liveAfter[b][k]);
                if (op == Op::Ret || op == Op::Throw || op == Op::ThrowError)
                    ended = true;
                break;
            }
            // An instruction whose emitter gave up (the code leaves there every time) has named no value. What comes
            // after it in the block never runs, and is compiled with the value the instruction would have made.
            if (g.defBase[i] != ssa::kNone) {
                const opt::Effects& e = ssa_->eff[i];
                for (std::size_t w = 0; w < e.wr.size(); ++w)
                    if (name_[e.wr[w]] == ssa::kNone)
                        name_[e.wr[w]] = g.defBase[i] + std::uint32_t(w);
            }
            ssaKeepsDefined(usePos_[i] + 1);
        }
        ssaKeepsDrop(blockEnd_[b]);
        if (!ended && !ssaFailed_)
            ssaEdge(b, bl.succs[0], true);
        ssaKeepsEnd();
        if (b == cacheEnd_)
            numOn_.clear();
        if (b == cacheEnd_ && !cacheSaved_.empty()) {
            for (const auto& [v, r] : cacheSaved_)
                sval_[v].reg = r;
            cacheSaved_.clear();
            cacheEnd_ = 0;
        }
        lastBlock = b;
    }
    if (ssaFailed_)
        return fail();
    a_.int3();

    // ---- ways in from the baseline code at loop heads and where a generator goes on: the frame is all written there ----
    std::vector<std::pair<std::uint32_t, std::uint32_t>> osr;
    // The label each way in leaves by. They live until the epoch sites are written below: `ssaEpochSite` keeps the address.
    std::vector<std::unique_ptr<Label>> entryBad;
    for (std::uint32_t b = 1; b < nb; ++b) {
        const ssa::Block& bl = g.blocks[b];
        if (!bl.reached || !((bl.loopHeader && !bl.noEntry) || bl.resume))
            continue;
        osr.emplace_back(bl.start, std::uint32_t(a_.here()));
        a_.reserveStack(spill_);
        ssaKeptSave();
        if (limitNeed_) {
            Label toBase, in;
            ssaEntryLimits(RBX, R13, 0, toBase);
            a_.jmp(in);
            a_.bind(toBase);
            a_.aluI(0, RSP, spill_);
            a_.movImm(RAX, reinterpret_cast<std::uint64_t>(base_->addressFor(bl.start)));
            a_.jmp(RAX);
            a_.bind(in);
        }
        // A slot the code takes to hold no cell, dead here: what the baseline code left there goes.
        for (unsigned r = 0; r < nregs; ++r)
            if (neverCell_[r] && !ssa::bitTest(bl.liveIn, r)) {
                if (def_) {
                    a_.mov(R(r), std::int32_t(kUndefined));
                    continue;
                }
                a_.mov(RDX, R(r));
                a_.mov(R(r), std::int32_t(kUndefined));
                release(RDX);
            }
        std::vector<std::uint8_t> done(g.values.size(), 0);
        Label& bad = *entryBad.emplace_back(std::make_unique<Label>());
        // A value that is not taken says which register it was (`VM::entryBlame`), so that the next compile knows what
        // the register held: one label per value checked, bound below.
        std::vector<std::pair<unsigned, std::unique_ptr<Label>>> blames;
        // What the frame brings must be what the graph says of it, and the graph knows only the ways it has. The baseline code
        // may have run another one: `if (o === null) x = 2;`, where `o` is a constant by now and the graph's `x` is 1. So all
        // that the code takes from how a value is made is tested here. First what needs a call, before anything is loaded.
        for (unsigned r = 0; r < nregs; ++r)
            if (const std::uint64_t what = ssaMadeAs(bl.nameIn[r])) {
                a_.mov(RDI, R12);
                a_.mov(RSI, R(r));
                a_.movImm(RDX, what);
                a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmSsaMadeAs));
                a_.callC(RAX);
                a_.test32(RAX, RAX);
                a_.jcc(CE, bad);
            }
        for (unsigned r = 0; r < nregs; ++r) {
            const std::uint32_t v = bl.nameIn[r];
            if (v == ssa::kNone)
                continue;
            if (done[v]) {  // (a second register of the value)
                a_.mov(RAX, R(r));
                a_.cmp(RAX, R(unsigned(std::find(bl.nameIn.begin(), bl.nameIn.end(), v) - bl.nameIn.begin())));
                a_.jcc(CNE, bad);
                continue;
            }
            done[v] = 1;
            Label& miss = *blames.emplace_back(r, std::make_unique<Label>()).second;
            a_.mov(RAX, R(r));
            // A `typeof` taken for "number": the code here did not pass its check, so the frame must hold that name. A
            // read taken for what the variable, global or method held when the code was made: the baseline code read it
            // before, and it may have been written since (`var n = o; o = 2;` then the loop), so the frame must hold that
            // value too.
            const ssa::Value& sv = g.values[v];
            const Op op = sv.kind == ssa::Value::Def ? code_->code[sv.at].opcode() : Op::Nop;
            if (sval_[v].isConst) {
                const bool taken = op == Op::TypeOf || op == Op::GetUpval || op == Op::GetBox || op == Op::GetGlobal || op == Op::GetProp;
                a_.movImm(RDX, sval_[v].bits);
                a_.cmp(RAX, RDX);
                a_.jcc(CNE, taken ? miss : bad);
            }
            if (v < virt_.size() && virt_[v]) {
                // A phi of objects never made (`ssaPlanLoopVirtual`): the object the baseline code has, of the shape,
                // its fields read into theirs. (Nothing else holds it: the copy an exit makes is as good.)
                const VirtObject& vo = virtObjs_[virtOf_[v]];
                needObject(RAX, miss);
                a_.cmpI32(mem(RAX, 0), std::int32_t(vo.shape));
                a_.jcc(CNE, miss);
                for (const VirtField& f : vo.fields) {
                    a_.mov(RCX, mem(RAX, kObjInline + std::int32_t(8 * f.index)));
                    if (f.value == ssa::kNone) {
                        a_.movImm(RDX, f.bits);
                        a_.cmp(RCX, RDX);
                        a_.jcc(CNE, miss);
                        continue;
                    }
                    if (sval_[f.value].isConst || !hasLoc(f.value))
                        continue;
                    const SVal& fv = sval_[f.value];
                    if (fv.rep == kRepI32) {
                        needInt(RCX, miss);
                        if (fv.reg >= 0)
                            a_.mov32(Reg(fv.reg), RCX);
                        else
                            a_.mov32(slotOf(f.value), RCX);
                    } else if (fv.rep == kRepF64) {
                        unboxDouble(0, RCX, RDX, &miss);
                        if (fv.reg >= 0)
                            a_.movaps(fv.reg, 0);
                        else
                            a_.movsdStore(slotOf(f.value), 0);
                    } else {
                        Label nc;
                        a_.test(RCX, R15);  // (a cell would want a count of its own: not taken)
                        a_.jcc(CNE, nc);
                        a_.test(RCX, RCX);
                        a_.jcc(CNE, miss);
                        a_.bind(nc);
                        storeTagged(f.value, RCX);
                    }
                }
                continue;
            }
            if (hasLoc(v)) {
                const SVal& sv = sval_[v];
                if (sv.rep == kRepI32) {
                    needInt(RAX, miss);
                    if (sv.reg >= 0)
                        a_.mov32(Reg(sv.reg), RAX);
                    else
                        a_.mov32(slotOf(v), RAX);
                } else if (sv.rep == kRepF64) {
                    unboxDouble(0, RAX, RDX, &miss);
                    if (sv.reg >= 0)
                        a_.movaps(sv.reg, 0);
                    else
                        a_.movsdStore(slotOf(v), 0);
                } else {
                    storeTagged(v, RAX);
                }
            }
            // A counter whose step makes no overflow check (`noOvf_`): not at the end of the int32s, which the tests of
            // this code keep it from.
            if (v < ovfGuard_.size() && ovfGuard_[v] && !sval_[v].isConst && sval_[v].rep == kRepI32) {
                needInt(RAX, miss);
                if (ovfGuard_[v] & 1) {
                    a_.aluI32(7, RAX, 2147483647);
                    a_.jcc(CE, miss);
                }
                if (ovfGuard_[v] & 2) {
                    a_.aluI32(7, RAX, -2147483647 - 1);
                    a_.jcc(CE, miss);
                }
            }
            // One never below zero in this code: a remainder below zero is the baseline code's, and may come from there.
            if (nonNeg_[v] && !sval_[v].isConst && sval_[v].rep == kRepI32) {
                a_.test32(RAX, RAX);
                a_.jcc(CS, bad);
            }
            // What the loop's code takes as known of it, and what is known of it by how it is made.
            const auto test = [&](std::uint8_t bits, std::uint32_t shape, Label& no) {
                if (bits & kVInt) {
                    needInt(RAX, no);
                } else if (bits & kVBool) {
                    a_.mov(RDX, RAX);
                    a_.aluI(4, RDX, -2);
                    a_.cmpI(RDX, std::int32_t(kFalse));
                    a_.jcc(CNE, no);
                } else if (bits & (kVObj | kVArray | kVTyped | kVKinds)) {
                    needObject(RAX, no);
                    if (bits & (kVArray | kVTyped | kVKinds)) {
                        a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(bits & kVArray ? ObjClass::Array : bits & kVTyped ? ObjClass::TypedArray
                                                                  : bits & kVNumArr ? ObjClass::NumArray : ObjClass::IntArray));
                        a_.jcc(CNE, no);
                    }
                    if (bits & kVTyped) {
                        a_.cmpI8(mem(RAX, kTypedKind), typedKind_[v]);
                        a_.jcc(CNE, no);
                    }
                } else if (bits & kVNotCell) {
                    Label ok;
                    a_.test(RAX, R15);
                    a_.jcc(CNE, ok);
                    a_.test(RAX, RAX);
                    a_.jcc(CNE, no);
                    a_.bind(ok);
                }
                if (shape) {
                    // (A shape the head takes as known: of a value from before a loop that changes none, or of a phi of
                    // objects made in it.)
                    a_.test(RAX, R15);
                    a_.jcc(CNE, no);
                    a_.cmpI32(mem(RAX, 0), std::int32_t(shape));
                    a_.jcc(CNE, no);
                }
            };
            if (!sval_[v].isConst && sval_[v].rep == kRepTagged)
                test(std::uint8_t(vDef_[v] | (ssaMadeObject(g, v) ? kVObj : 0)), 0, bad);
            for (const Fact& f : headerFacts_[b])
                if (f.v == v)
                    test(std::uint8_t(f.bits & ~vDef_[v]), f.shape, miss);
        }
        // The globals read before the loops this head is in, and what is checked of them. (A value that is dead at this head,
        // in code that leaves the loop around it, is not loaded, and nothing from here on reads what a test of it lets pass.)
        const auto loaded = [&](std::uint32_t v) { return v != ssa::kNone && (sval_[v].isConst || done[v]); };
        for (std::uint32_t h = 1; h <= b; ++h) {
            if (loopGuards_[h].globals.empty() && !loopGuards_[h].epoch && loopGuards_[h].strs.empty() && loopGuards_[h].protoSlots.empty() &&
                loopGuards_[h].getters.empty() && loopGuards_[h].props.empty() && loopGuards_[h].news.empty() && loopGuards_[h].shapes.empty() &&
                std::none_of(loopGuards_[h].kinds.begin(), loopGuards_[h].kinds.end(), [&](const KindGuard& k) { return sval_[k.first].isConst; }))
                continue;
            std::uint32_t lastB = h;
            for (std::uint32_t q = h + 1; q < nb && g.blocks[q].start < g.blocks[h].loopEnd; ++q)
                if (g.blocks[q].reached)
                    lastB = q;
            if (b > lastB)
                continue;
            if (loopGuards_[h].epoch)
                ssaEpochSite(bad);
            for (std::uint32_t gi : loopGuards_[h].globals) {
                const std::uint32_t v = ssa_->defBase[gi];
                ssaGlobalRead(gi, bad);
                storeTagged(v, RAX);
                done[v] = 1;
                if (std::find(loopGuards_[h].arrays.begin(), loopGuards_[h].arrays.end(), v) != loopGuards_[h].arrays.end()) {
                    needObject(RAX, bad);
                    a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Array));
                    a_.jcc(CNE, bad);
                }
            }
            for (std::uint32_t v : loopGuards_[h].strs)
                if (loaded(v)) {
                    loadValue(v, RAX);
                    needString(RAX, bad);
                }
            ssaProtoGuards(loopGuards_[h], bad);
            for (const auto& [v, i] : loopGuards_[h].getters)
                if (loaded(v))
                    ssaGetterGuard(v, i, bad);
            // (The shape of a constant object the loop takes as checked: it is in no register here.)
            for (const auto& [cv, shape] : loopGuards_[h].shapes)
                if (sval_[cv].isConst) {
                    loadValue(cv, RAX);
                    a_.cmpI32(mem(RAX, 0), std::int32_t(shape));
                    a_.jcc(CNE, bad);
                }
            // (Likewise the kind of a constant array.)
            for (const KindGuard& k : loopGuards_[h].kinds)
                if (sval_[k.first].isConst) {
                    loadValue(k.first, RAX);
                    a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(k.second == kVNumArr ? ObjClass::NumArray : ObjClass::IntArray));
                    a_.jcc(CNE, bad);
                }
            for (const LoopGuards::Prop& p : loopGuards_[h].props)
                if (loaded(p.obj)) {
                    ssaHoistedProp(p, bad, true);
                    done[ssa_->defBase[p.at]] = 1;
                }
            for (std::uint32_t j : loopGuards_[h].codes)
                if (loaded(ssaValueBefore(j, code_->code[j].a)))
                    ssaCodeTest(j, bad);
            for (std::uint32_t j : loopGuards_[h].news) {
                if (!loaded(ssaValueBefore(j, code_->code[j].b)))
                    continue;
                SsaNew np;
                if (ssaNewPlan(j, &np))
                    ssaNewGuards(ssaValueBefore(j, code_->code[j].b), np, bad);
                else
                    a_.jmp(bad);
            }
        }
        if (loopGuards_[b].box != ssa::kNone)
            ssaPromBoxLoad(bad);
        // The registers of the loop with a cache this head is in (its own, or one around it).
        for (std::uint32_t h = 1; h <= b; ++h)
            if ((!loopCache_[h].empty() || !ssaLoopNums_[h].empty()) && b <= loopLast_[h])
                ssaLoadLoopCache(h, &bad);
        a_.jmp(blockLabel_[b]);
        Label blamed;
        for (auto& [r, l] : blames) {
            if (!l->waited())
                continue;
            a_.bind(*l);
            a_.movImm(RAX, std::uint64_t(r) + 1);
            a_.jmp(blamed);
        }
        a_.bind(bad);
        a_.movImm(RAX, 0);
        a_.bind(blamed);
        a_.mov(mem(R12, kVmEntryBlame), RAX);
        ssaKeptRestore();
        a_.aluI(0, RSP, spill_);
        a_.mov(RDI, R12);
        a_.movImm(RSI, std::uint64_t(bl.start));
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmOptLoopEntryFail));
        a_.callC(RAX);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(base_->addressFor(bl.start)));
        a_.jmp(RAX);
    }
    if (def_ && limitNeed_) {
        // The limits failed on the way in with arguments in registers: out of this frame, and on in the baseline code.
        if (!epochSites_.empty() && epochSites_.back().first == a_.here())
            a_.nop();  // (the place of an epoch check is not this code's)
        a_.bind(argsToBase);
        ssaKeptRestore();
        a_.mov(RDI, RBX);
        a_.mov(RSI, R13);
        a_.leave(RBX, R13, 8 + spill_);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(base_->rx));
        a_.jmp(RAX);
    }
    emitTails();
    a_.finishPool();
    if (virtRead_) {
        // Code read an object that is never made (`ssaPlanVirtual` let a use through): not taken.
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
        if (std::getenv("SSA_VIRTDBG"))
            std::fprintf(stderr, "virtual object read: compile dropped\n");
#endif
        return fail();
    }
    CodeSpan span = a_.failed() ? CodeSpan{} : allocateCode(a_.buf.size());
    if (!span)
        return fail();
    a_.linkSites(span.rx, vm_.siteCode);
    commitCode(span, a_.buf.data(), a_.buf.size());
    if (const char* mapFile = std::getenv("T2MAP")) {
        // One line per instruction: code address, function, line, opcode, offset, bytecode index, and n (native), g
        // (generic, through ssaGeneric) or e (eliminated).
        if (std::FILE* f = std::fopen(mapFile, "a")) {
            const std::string nm = mapName(code_);
            for (std::uint32_t j = 0; j < n_; j += length(j))
                if (offsets_[j] != ~0u)
                    std::fprintf(f, "%llx %s %u %s %u %u %c\n", static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(span.rx)),
                                 nm.c_str(), unsigned(code_->lines.empty() ? 0 : code_->lines[0]), opName(code_->code[j].opcode()),
                                 unsigned(offsets_[j]), unsigned(j), elim_[j] ? 'e' : native_[j] ? 'n' : 'g');
            std::fclose(f);
        }
    }
    auto* t = new Tier2Code;
    t->rx = span.rx;
    t->bytes = span.bytes;
    t->entry = t->rx;
    t->argsEntry = def_ ? t->rx + argsAt : nullptr;
    t->osr.assign(osr.begin(), osr.end()); osr.clear();
    t->ctor = ssaCtor_;
    t->patched = Asm::kPatches;
    for (const auto& [at, bad] : epochSites_)
        t->epochSites.emplace_back(std::uint32_t(at), std::uint32_t(bad->pos));
    for (const auto& [at, out] : pollSites_)
        t->pollSites.emplace_back(std::uint32_t(at), std::uint32_t(out->pos));
    t->validities.assign(validities_.begin(), validities_.end()); validities_.clear();
    t->held.assign(held_.begin(), held_.end()); held_.clear();
    t->exitRecs = std::move(exitBlock_);
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    perfMapNote(t->rx, t->bytes, code_, "js3");
#endif
    return t;
}

void Baseline::emitSsaTails()
{
    emitColdPaths();
    for (Undo& u : undos_) {
        a_.bind(u.label);
        if (u.from < 0)
            a_.aluI32(u.add ? 0 : 5, u.to, u.imm);
        else
            a_.alu32(u.add ? 0 : 5, u.to, Reg(u.from));
        a_.jmp(*u.bad);
    }
    // A way out that a guard takes is seldom taken: it is a record of what goes where (the slots to write, each with
    // where its value is), read by one routine of this code (`scriptVmSsaExit`). Only a way on in the baseline code with
    // no guard failed (kind 3) is code of its own, as it is part of the function's usual path.
    std::vector<std::uint64_t> recs;
    recs.push_back(reinterpret_cast<std::uint64_t>(base_));
    recs.push_back(def_ ? 1 : 0);
    bool lazy = false;
    for (SsaExit& e : ssaExits_) {
        a_.bind(e.label);
        name_ = e.name;
        frame_ = e.frame;
        // Every live register that has a value: with nothing overwritten, `ssaSyncSet` of them all is just these.
        if (e.kind == 3) {
            std::vector<unsigned> all;
            for (unsigned r = 0; r < code_->nregs; ++r)
                if (ssa::bitTest(e.live, r) && name_[r] != ssa::kNone)
                    all.push_back(r);
            ssaSyncEmit(all);
            ssaKeptRestore();
            a_.aluI(0, RSP, spill_);
            a_.movImm(RAX, reinterpret_cast<std::uint64_t>(base_->addressFor(e.i)));
            a_.jmp(RAX);
            continue;
        }
        const std::size_t at = recs.size();
        recs.push_back(0);
        recs.push_back(reinterpret_cast<std::uint64_t>(base_->addressFor(e.i + length(e.i))));
        std::uint64_t count = 0;
        for (unsigned r = 0; r < code_->nregs; ++r) {
            const std::uint32_t v = name_[r];
            if (!ssa::bitTest(e.live, r) || v == ssa::kNone || frame_[r] == v)
                continue;
            if (v < virt_.size() && virt_[v]) {
                // An object never made: made by the routine (where 7), of its shape, with what was stored.
                const VirtObject& vo = virtObjs_[virtOf_[v]];
                const std::uint64_t oldFlags = frame_[r] == ssa::kNone || mayBeCell(frame_[r]) ? 2u : 0u;
                auto field = [&](const VirtField& f) {
                    if (f.value == ssa::kNone || sval_[f.value].isConst) {
                        recs.push_back(f.index | (std::uint64_t(6) << 16));
                        recs.push_back(f.value == ssa::kNone ? f.bits : sval_[f.value].bits);
                        return;
                    }
                    const SVal& fs = sval_[f.value];
                    const std::uint64_t where = (fs.reg >= 0 ? 0 : 3) + (fs.rep == kRepI32 ? 1 : fs.rep == kRepF64 ? 2 : 0);
                    const std::uint64_t loc = fs.reg >= 0 ? std::uint64_t(fs.reg) : std::uint64_t(std::uint32_t(slotOf(f.value).disp));
                    recs.push_back(f.index | (where << 16) | (loc << 32));
                };
                if (vo.kind == 1) {
                    // A box never made (where 8): its value (the name of the box in the record), what it holds.
                    recs.push_back(r | (std::uint64_t(8) << 16) | (oldFlags << 24) | (std::uint64_t(1) << 32));
                    recs.push_back(v);
                    field(vo.fields[0]);
                } else if (vo.kind == 2) {
                    // A function never made (where 9): its code, its value, then for each variable its box's value and
                    // what that box holds.
                    recs.push_back(r | (std::uint64_t(9) << 16) | (oldFlags << 24) | (std::uint64_t(vo.fields.size()) << 32));
                    recs.push_back(reinterpret_cast<std::uint64_t>(vo.child));
                    recs.push_back(v);
                    for (std::size_t u = 0; u < vo.fields.size(); ++u) {
                        recs.push_back(vo.boxes[u]);
                        field(vo.fields[u]);
                    }
                } else {
                    recs.push_back(r | (std::uint64_t(7) << 16) | (oldFlags << 24) | (std::uint64_t(vo.fields.size()) << 32));
                    recs.push_back(std::uint64_t(vo.shape) | (std::uint64_t(vo.aux) << 32));
                    recs.push_back(std::uint64_t(v) << 32);
                    for (const VirtField& f : vo.fields)
                        field(f);
                }
                ++count;
                continue;
            }
            const SVal& s = sval_[v];
            const std::uint64_t flags = (mayBeCell(v) ? 1u : 0u) | (frame_[r] == ssa::kNone || mayBeCell(frame_[r]) ? 2u : 0u);
            const std::uint64_t where = s.isConst ? 6 : (s.reg >= 0 ? 0 : 3) + (s.rep == kRepI32 ? 1 : s.rep == kRepF64 ? 2 : 0);
            const std::uint64_t loc = s.isConst ? 0 : s.reg >= 0 ? std::uint64_t(s.reg) : std::uint64_t(std::uint32_t(slotOf(v).disp));
            recs.push_back(r | (where << 16) | (flags << 24) | (loc << 32));
            if (s.isConst)
                recs.push_back(s.bits);
            ++count;
        }
        recs[at] = e.i | (std::uint64_t(e.kind) << 32) | (count << 40);
        a_.movImm(RAX, at);
        a_.jmp(lazyExit_);
        lazy = true;
    }
    if (lazy) {
        exitBlock_.assign(recs.begin(), recs.end());
        // The registers a value can be in, where the routine finds them (by register number; doubles after them).
        a_.bind(lazyExit_);
        a_.aluI(5, RSP, kSsaExitSave);
        for (int r : {int(R8), int(R9), int(R10), int(R11)})
            a_.mov(mem(RSP, 8 * r), Reg(r));
        for (int k = 0; k < Asm::kExtraGpr + int(Asm::kSsaGpr23); ++k)
            a_.mov(mem(RSP, 8 * (16 + k)), Reg(16 + k));
        for (int x = 2; x < 2 + 14 + Asm::kExtraXmm; ++x)
            a_.movsdStore(mem(RSP, 8 * (24 + x)), x);
        a_.mov(RDI, R12);
        a_.mov(RSI, RAX);
        a_.mov(RDX, RSP);
        a_.movImm(RCX, reinterpret_cast<std::uint64_t>(exitBlock_.data()));
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmSsaExit));
        a_.callC(RAX);
        a_.aluI(0, RSP, kSsaExitSave);
        ssaKeptRestore();
        a_.aluI(0, RSP, spill_);
        a_.test(RDX, RDX);
        a_.jcc(CE, tailBase_);
        a_.jmp(RDX);
    }
}

// ---- M2: what is known of values, exits, and the instructions done in place ----

void Baseline::ssaKnow(std::uint32_t v, std::uint8_t bits, std::uint32_t shape)
{
    vKnown_[v] |= bits;
    if (shape)
        vShape_[v] = shape;
    touched_.push_back(v);
}

std::vector<Baseline::Fact> Baseline::ssaFacts()
{
    std::vector<std::uint32_t> vs = touched_;
    std::sort(vs.begin(), vs.end());
    vs.erase(std::unique(vs.begin(), vs.end()), vs.end());
    std::vector<Fact> out;
    for (std::uint32_t v : vs)
        if (vKnown_[v] != vDef_[v] || vShape_[v])
            out.push_back(Fact{v, vKnown_[v], vShape_[v]});
    return out;
}

bool Baseline::ssaGlobalConst(std::uint32_t i, std::uint64_t* bits)
{
    if (ssaOn_ < 2 || (i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed)))
        return false;
    std::uint8_t attrs = 0;
    const JSValue* slot = vm_.globalVar(*code_, code_->atoms[code_->code[i].b], &attrs);
    if (!slot || (attrs & attr::kAccessor) || slot->isUndefined() || slot->isHole() || slot->isUninit() ||
        !vm_.watchGlobal(vm_.globalSlotIndex(slot)))
        return false;
    if (slot->isCell())
        holdValue(*slot);
    *bits = slot->bits;
    return true;
}

bool Baseline::ssaMethodConst(std::uint32_t i, std::uint64_t* bits)
{
    if (ssaOn_ < 2)
        return false;
    const std::vector<ReadEntry> es = ssaReadEntries(i);
    JSValue f = JSValue::undefined();
    for (const ReadEntry& e : es) {
        const Shape* s = liveShape(e.shape);
        if (!e.holder || e.absent || !s || !s->proto)
            return false;
        const JSValue v = *e.holder->slotAt(e.index);
        if (!isFunction(v) || (!f.isUndefined() && v != f))
            return false;
        f = v;
    }
    if (f.isUndefined())
        return false;
    for (const ReadEntry& e : es)
        if (!vm_.watchMethod(liveShape(e.shape)->proto, e.holder))
            return false;
    // (Watching moves a holder to another shape, not a property of it to another slot.)
    holdValue(f);
    *bits = f.bits;
    return true;
}

/// Whether the instruction that made value `v` makes an object, whatever happens.
bool Baseline::ssaMadeObject(const ssa::Graph& g, std::uint32_t v) const
{
    if (v == ssa::kNone || g.values[v].kind != ssa::Value::Def)
        return false;
    const Op op = code_->code[g.values[v].at].opcode();
    return op == Op::NewObject || op == Op::NewArray || op == Op::Closure;
}

/// What `scriptVmSsaMadeAs` is to test of a value that comes in from the baseline code: 0 nothing, 1 one of the names that
/// `typeof` gives, 2 a character as a read of one gives it, else the code (`CodeBlock`) of the function that it is.
std::uint64_t Baseline::ssaMadeAs(std::uint32_t v) const
{
    if (v == ssa::kNone || sval_[v].isConst || ssa_->values[v].kind != ssa::Value::Def)
        return 0;
    const std::uint32_t at = ssa_->values[v].at;
    const Ins& in = code_->code[at];
    if (in.opcode() == Op::TypeOf)
        return 1;
    if (native_[at] && ssaStringSite(at) && !ssaPrivateSite(at))
        return 2;
    return in.opcode() == Op::Closure && in.a == ssa_->values[v].reg && in.b < code_->children.size()
               ? reinterpret_cast<std::uint64_t>(code_->children[in.b]) : 0;
}

/// The read at `i` of a property that a literal made here does not have, nor anything it inherits from (its cache says so):
/// undefined, while the chain is as it is (`watchMethod`).
bool Baseline::ssaAbsentConst(const ssa::Graph& g, std::uint32_t i, std::uint64_t* bits)
{
    if (ssaOn_ < 2 || i >= g.blockOf.size() || g.blockOf[i] == ssa::kNone || !g.blocks[g.blockOf[i]].reached)
        return false;
    const std::uint32_t v = ssaValueBefore(i, code_->code[i].b);
    if (!ssaMadeObject(g, v) || code_->code[g.values[v].at].opcode() != Op::NewObject)
        return false;
    const std::vector<ReadEntry> es = ssaReadEntries(i);
    if (es.empty())
        return false;
    for (const ReadEntry& e : es) {
        const Shape* s = liveShape(e.shape);
        if (!e.absent || !s || s->isDictionary())
            return false;
        JSObject* last = s->proto;
        while (last && last->proto(vm_))
            last = last->proto(vm_);
        if (last && !vm_.watchMethod(s->proto, last))
            return false;
    }
    *bits = kUndefined;
    return true;
}

bool Baseline::ssaUpvalConst(std::uint32_t i, std::uint64_t* bits)
{
    const Ins& in = code_->code[i];
    if (ssaOn_ < 2 || (i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed)))
        return false;
    Box* box;
    CodeBlock* of = nullptr;
    if (in.opcode() == Op::GetBox) {
        box = namedBox(i);
        if (!box)
            return false;
    } else {
        CodeBlock* const body = code_->gen && code_->gen->of ? code_->gen->of : code_;  // (of a generator's step)
        JSFunction* f = body->only;
        if (!f && body->gen && body->gen->start)
            f = onlyFunctionOf(body->gen->start);  // (it runs what starts the generator)
        else if (f && f->code != body)
            f = nullptr;
        if (body->made == 1 && f && in.b < f->nUpvals()) {
            box = f->upvals()[in.b];
            of = body;
        } else if (!(box = vm_.sharedBox(body, in.b))) {
            return false;
        }
    }
    const JSValue v = box->value;
    if ((box->h.aux & Box::kNotConstant) || (box->h.aux & Box::kWrites) == Box::kWrites || v.isUndefined() || v.isHole() || v.isUninit())
        return false;
    vm_.watchBox(box);
    if (of) {
        of->singleAssumed = true;
        vm_.restOn(of);
    }
    if (v.isCell())
        holdValue(v);
    *bits = v.bits;
    return true;
}

void Baseline::ssaEpochCheck(std::uint32_t i)
{
    if (epochSeen_)
        return;
    ssaEpochSite(ssaExit(i));
    epochSeen_ = true;
}

/// Nothing where code can be patched: once the epoch moves, a jump to `bad` is written over the instruction that comes next.
/// (Whatever way leads there has come past another such place since, or is as it is for `bad` too.)
void Baseline::ssaEpochSite(Label& bad)
{
    if (Asm::kPatches) {
        // The instruction that comes next is written over with the jump out. When it is a check's already (the check
        // before made no code: a global read as a constant), that way out stays: it resumes before what was read then,
        // and a jump to this one would resume after it with the constant that no longer holds.
        if (epochSites_.empty() || epochSites_.back().first != a_.here())
            epochSites_.emplace_back(a_.here(), &bad);
        return;
    }
    a_.cmpI32(mem(R12, kVmGlobalEpoch), std::int32_t(vm_.globalEpoch));
    a_.jcc(CNE, bad);
}

JSTypedArray* Baseline::ssaKnownTyped(std::uint32_t v, ElemKind kind) const
{
    if (!sval_[v].isConst)
        return nullptr;
    const JSValue k = JSValue::raw(sval_[v].bits);
    if (!isObject(k) || asObject(k)->cls() != ObjClass::TypedArray)
        return nullptr;
    auto* t = static_cast<JSTypedArray*>(asObject(k));
    if (immutableView(t) || t->kind != kind || !t->data || !t->length || t->tracking)
        return nullptr;
    if (t->ownsBytes())
        return t;  // its own bytes: they neither move nor change size (a buffer made for them later is not resizable)
    if (!isObject(t->buffer))
        return nullptr;
    const Rare* r = asObject(t->buffer)->rare();
    return r && r->ext && !static_cast<const BufferState*>(r->ext)->resizable ? t : nullptr;
}

bool Baseline::ssaLoadElim(ssa::Graph& g)
{
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    if (std::getenv("SSA_NOELIM"))
        return false;
    static int left = std::getenv("SSA_ELIM") ? std::atoi(std::getenv("SSA_ELIM")) : 0x7fffffff;
    if (left-- <= 0)
        return false;
#endif
    const std::uint32_t nb = std::uint32_t(g.blocks.size());
    // What is known to be in a slot: `obj` the value of the object (or a box, or none for an upvalue), `shape` the shape it
    // was found to have (1: a box's value, 0: an upvalue).
    struct Known
    {
        std::uint32_t obj, shape, index, value;
    };
    constexpr std::uint32_t kElem = ~0u;  // in `shape`: an element, `index` the value of its index
    constexpr std::uint32_t kFnBox = kElem - 64;  // in `shape`: the box of variable `index` of a function (it never changes)
    std::vector<std::vector<Known>> out(nb);
    std::vector<std::uint8_t> done(nb, 0);
    std::vector<std::uint32_t> alias(g.values.size());
    for (std::uint32_t v = 0; v < alias.size(); ++v)
        alias[v] = v;
    auto real = [&](std::uint32_t v) {
        while (v != ssa::kNone && alias[v] != v)
            v = alias[v];
        return v;
    };
    bool any = false;
    std::vector<std::uint32_t> toNumericOf(n_, ssa::kNone);  // per `ToNumeric` of a number: the value it read
    // One name for each constant: a function run in place loads the box of its variable anew for each access
    // (`LoadK`), and each load is a value of its own that is the same box.
    std::vector<std::pair<std::uint64_t, std::uint32_t>> constants;
    auto one = [&](std::uint32_t v) {
        if (v == ssa::kNone || !sval_[v].isConst)
            return v;
        for (const auto& c : constants)
            if (c.first == sval_[v].bits)
                return c.second;
        if (constants.size() < 64)
            constants.emplace_back(sval_[v].bits, v);
        return v;
    };
    for (std::uint32_t b = 1; b < nb; ++b) {
        const ssa::Block& bl = g.blocks[b];
        if (!bl.reached)
            continue;
        std::vector<Known> k;
        bool first = true;
        if (!bl.loopHeader && !bl.resume)
            for (std::uint32_t p : bl.preds) {
                if (!g.blocks[p].reached)
                    continue;  // (not in this code: a guard's call the long way)
                if (p >= b || !done[p]) {
                    k.clear();
                    break;
                }
                if (first) {
                    k = out[p];
                } else {
                    for (std::size_t x = 0; x < k.size();) {
                        bool same = false;
                        for (const Known& o : out[p])
                            same = same || (o.obj == k[x].obj && o.shape == k[x].shape && o.index == k[x].index && o.value == k[x].value);
                        if (same) {
                            ++x;
                        } else {
                            k[x] = k.back();
                            k.pop_back();
                        }
                    }
                }
                first = false;
            }
        std::vector<std::uint32_t> names = bl.nameIn;
        for (std::uint32_t& v : names)
            v = real(v);
        auto find = [&](std::uint32_t obj, std::uint32_t shape, std::uint32_t index) {
            for (const Known& x : k)
                if (x.obj == obj && x.shape == shape && x.index == index)
                    return x.value;
            return ssa::kNone;
        };
        auto forget = [&](std::uint32_t shape, std::uint32_t index) {
            for (std::size_t x = 0; x < k.size();) {
                if (k[x].shape == shape && (shape <= 1 || k[x].index == index)) {
                    k[x] = k.back();
                    k.pop_back();
                } else {
                    ++x;
                }
            }
        };
        // The value an index is: `ToNumeric` of a number is that number (the old value of `i++`).
        auto same = [&](std::uint32_t v) {
            while (v != ssa::kNone && g.values[v].kind == ssa::Value::Def && code_->code[g.values[v].at].opcode() == Op::ToNumeric) {
                const std::uint32_t from = toNumericOf[g.values[v].at];
                if (from == ssa::kNone)
                    break;
                v = from;
            }
            return v;
        };
        auto forgetElems = [&](bool typed) {
            for (std::size_t x = 0; x < k.size();) {
                if (typed ? k[x].shape < kElem && k[x].shape >= kElem - 32 : k[x].shape == kElem) {
                    k[x] = k.back();
                    k.pop_back();
                } else {
                    ++x;
                }
            }
        };
        for (std::uint32_t i = bl.start; i < bl.end; i = opt::nextOf(*code_, i)) {
            const Ins& in = code_->code[i];
            const Op op = in.opcode();
            const opt::Effects& e = ssa_->eff[i];
            ElemKind kind;
            // Whatever could run other code, or write what is not known here: all of it is forgotten. (An element of a plain
            // array may be the runtime's to find.)
            const bool quiet = native_[i] && !((op == Op::GetElem || op == Op::PutElem) && !(op == Op::GetElem && ssaPrivateSite(i)) &&
                                               ssaElemPlan(i, op == Op::PutElem, &kind) == 1 && !(op == Op::GetElem && ssaElemQuiet(i)) &&
                                               !(op == Op::PutElem && lirGone_[i])) &&
                               !(op == Op::GetProp && ssaColdRead(i)) && !(op == Op::Call && (pushOf_[i] || ssaTablePut(i) || ssaPromiseSite(i)));
            // A value kept past the register it was read into has no owner of its own: an allocation may scan the frames, and a
            // store of a counted frame may free what held it.
            if (op == Op::Closure || op == Op::NewBox) {
                // Makes a cell, runs no code and writes nothing known here: what is no cell stays known.
                for (std::size_t x = 0; x < k.size();) {
                    if (k[x].value != ssa::kNone && !mayBeCell(k[x].value)) {
                        ++x;
                    } else {
                        k[x] = k.back();
                        k.pop_back();
                    }
                }
            } else if (!quiet || op == Op::New || op == Op::IterInit || op == Op::IterNext || op == Op::IterPair || op == Op::IterClose ||
                (op == Op::Call && leafOf_[i] && !host::numberEntry(leafOf_[i]) && leafOf_[i]->rare()->native == regexpTestNative()) ||
                (!def_ && (op == Op::PutProp || op == Op::PutUpval || op == Op::PutBox || op == Op::PutElem)))
                k.clear();  // (a RegExp's `test` writes its `lastIndex`)
            // An element: of a plain array (`kElem`), of a typed array of a kind (`kElem` less one, less the kind). A store
            // into a typed array, or through a view, may change an element of any typed array (they share buffers); a new
            // `length` takes elements away.
            // So may a function of WebAssembly, whose memory they show.
            if (op == Op::PutElem || (op == Op::Call && (viewOf_[i] || (leafOf_[i] && host::numberEntry(leafOf_[i])))))
                forgetElems(true);
            if (op == Op::PutElem || op == Op::ArrayPush || (op == Op::Call && pushOf_[i]))
                forgetElems(false);  // (one that goes without the runtime, `lirGone_`, forgets nothing else)
            if (op == Op::PutProp && code_->atoms[in.b] == vm_.atoms.length)
                forgetElems(false);
            std::uint32_t found = ssa::kNone, obj = ssa::kNone, shape = 0, index = 0;
            bool read = false;
            if (native_[i] && op == Op::GetProp && !sval_[g.defBase[i]].isConst) {
                const std::vector<ReadEntry> es = ssaReadEntries(i);
                if (es.size() == 1 && !es[0].holder && !es[0].absent && !es[0].view) {
                    read = true;
                    obj = one(names[in.b]);
                    shape = es[0].shape;
                    index = es[0].index;
                }
            } else if (native_[i] && op == Op::GetUpval && !sval_[g.defBase[i]].isConst) {
                read = true;
                index = in.b;
            } else if (native_[i] && op == Op::GetBox && !sval_[g.defBase[i]].isConst) {
                read = true;
                obj = one(names[in.b]);
                shape = 1;
            } else if (native_[i] && op == Op::FnBox && names[in.b] != ssa::kNone) {
                // The box of a variable of a function: the one its `Closure` took here, or an earlier read gave.
                read = true;
                obj = names[in.b];
                shape = kFnBox;
                index = in.c;
            } else if (native_[i] && op == Op::GetElem && !ssaPrivateSite(i)) {
                // The same element of the same array, with no store between: the same value (the first read left the code
                // if it found no array, no int32 index or no element).
                const int plan = ssaElemPlan(i, false, &kind);
                if (plan == 2 || (plan == 1 && ssaElemQuiet(i))) {
                    read = true;
                    obj = names[in.b];
                    shape = plan == 1 ? kElem : kElem - 1 - std::uint32_t(kind);
                    index = same(names[in.c]);
                }
            }
            if (read)
                found = find(obj, shape, index);
            if (found != ssa::kNone) {
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
                if (std::getenv("SSA_ELIMDBG"))
                    std::fprintf(stderr, "elim %s @%u %s v%u := v%u\n", code_->name ? toUtf8(static_cast<StringCell*>(code_->name)->text()).c_str() : "anon", i, opName(op), g.defBase[i], found);
#endif
                if (lirChecked_[i] && g.values[found].kind == ssa::Value::Def)
                    lirChecked_[g.values[found].at] = 1;  // the read that is left makes its checks
                alias[g.defBase[i]] = found;
                g.defBase[i] = found;
                elim_[i] = 1;
                any = true;
                names[in.a] = found;
                continue;
            }
            if (native_[i] && (op == Op::PutProp || op == Op::InitProp)) {
                const InlineCache& ic = code_->caches[code_->code[i + 1].a];
                const std::uint32_t o = one(names[in.a]);
                if (ic.next == 0 && ic.pad) {
                    // A store under one of several shapes: each of those slots may be the one written.
                    forget(ic.shape, ic.index);
                    if (ic.pad <= code_->poly.size())
                        for (std::uint8_t pe = 0; pe < code_->poly[ic.pad - 1].n; ++pe)
                            forget(code_->poly[ic.pad - 1].e[pe].shape, code_->poly[ic.pad - 1].e[pe].index);
                } else if (ic.next == 0) {
                    forget(ic.shape, ic.index);
                    k.push_back({o, ic.shape, ic.index, names[in.c]});
                } else {
                    const std::size_t had = k.size();
                    for (std::size_t x = 0; x < had; ++x)
                        if (k[x].obj == o && k[x].shape == ic.shape)
                            k.push_back({o, ic.next, k[x].index, k[x].value});
                    k.push_back({o, ic.next, ic.index, names[in.c]});
                }
            } else if (op == Op::PutUpval || op == Op::PutBox) {
                // A box and an upvalue may be the same variable.
                forget(0, 0);
                forget(1, 0);
                if (native_[i] && op == Op::PutUpval)
                    k.push_back({ssa::kNone, 0, in.a, names[in.b]});
                else if (native_[i])
                    k.push_back({one(names[in.a]), 1, 0, names[in.b]});
            }
            if (op == Op::Mov) {
                names[in.a] = names[in.b];
                continue;
            }
            if (op == Op::ToNumeric && native_[i] && names[in.b] != ssa::kNone &&
                (sval_[names[in.b]].rep == kRepI32 || sval_[names[in.b]].rep == kRepF64))
                toNumericOf[i] = names[in.b];
            const std::uint32_t boxHeld = op == Op::NewBox ? one(names[in.a]) : ssa::kNone;
            // A function made here: the boxes of its variables are those its registers hold now.
            if (op == Op::Closure && in.b < code_->children.size() && g.defBase[i] != ssa::kNone) {
                const CodeBlock* child = code_->children[in.b];
                for (std::size_t u = 0; u < child->upvals.size() && u < 8; ++u) {
                    const UpvalDesc& ud = child->upvals[u];
                    const unsigned r = ud.index + closureBase(in);
                    if (ud.fromParentLocal && r < names.size() && names[r] != ssa::kNone)
                        k.push_back({g.defBase[i], kFnBox, std::uint32_t(u), names[r]});
                }
            }
            for (std::size_t w = 0; w < e.wr.size(); ++w)
                names[e.wr[w]] = g.defBase[i] + std::uint32_t(w);
            if (read)
                k.push_back({obj, shape, index, g.defBase[i]});
            // A box just made holds what its register held (no cell: read as itself).
            if (op == Op::NewBox && boxHeld != ssa::kNone && g.defBase[i] != ssa::kNone && !mayBeCell(boxHeld))
                k.push_back({g.defBase[i], 1, 0, boxHeld});
            // An object made in place holds what its constructor stored: an argument that is no cell is read as itself.
            if (op == Op::New && native_[i] && g.defBase[i] != ssa::kNone) {
                SsaNew np;
                if (ssaNewPlan(i, &np))
                    for (const SsaNew::Store& st : np.stores) {
                        if (st.arg < 0 || in.b + 2u + unsigned(st.arg) >= names.size())
                            continue;
                        const std::uint32_t x = one(names[in.b + 2u + unsigned(st.arg)]);
                        if (x != ssa::kNone && !mayBeCell(x))
                            k.push_back({g.defBase[i], np.shape, st.index, x});
                    }
            }
            if (k.size() > 64)
                k.clear();
        }
        out[b] = std::move(k);
        done[b] = 1;
    }
    if (!any)
        return false;
    for (ssa::Block& bl : g.blocks) {
        for (std::uint32_t& v : bl.nameIn)
            v = real(v);
        for (std::uint32_t& v : bl.nameOut)
            v = real(v);
    }
    for (ssa::Value& sv : g.values)
        for (std::uint32_t& v : sv.in)
            v = real(v);
    return true;
}

void Baseline::ssaForgetShapes()
{
    epochSeen_ = false;
    slotNum_.clear();
    for (std::uint32_t v : touched_) {
        vShape_[v] = 0;
        vKnown_[v] &= std::uint8_t(~kVKinds);
    }
    // (The loops around it checked these, and the runtime's way back checked them again.)
    for (const KindGuard& k : ssaKindGuardsAt(curIns_))
        ssaKnow(k.first, std::uint8_t(kVObj | k.second));
}

std::vector<Baseline::KindGuard> Baseline::ssaKindGuardsAt(std::uint32_t i) const
{
    std::vector<KindGuard> out;
    for (std::uint32_t h : kindLoops_) {
        const ssa::Block& hb = ssa_->blocks[h];
        if (hb.start <= i && i < hb.loopEnd)
            out.insert(out.end(), loopGuards_[h].kinds.begin(), loopGuards_[h].kinds.end());
    }
    return out;
}

/// The kinds of plain array (`elemprof`) to make code for at the element access `i` of value `v`: the one it is known to
/// be, else those the site has met.
std::uint8_t Baseline::ssaKindsOf(std::uint32_t i, std::uint32_t v) const
{
    return known(v, kVArray) ? elemprof::kArray : known(v, kVNumArr) ? elemprof::kNumArray
           : known(v, kVIntArr) ? elemprof::kIntArray : ssaElemKinds(i);
}

void Baseline::ssaConstKind(std::uint32_t i, std::uint32_t v)
{
    const std::uint32_t rep = i < constKindRep_.size() ? constKindRep_[i] : ssa::kNone;
    if (rep != ssa::kNone && v != ssa::kNone && sval_[v].isConst && sval_[v].bits == sval_[rep].bits)
        ssaKnow(v, std::uint8_t(kVObj | constKindBit_[i]));
}

void Baseline::ssaResetFacts()
{
    epochSeen_ = false;
    slotNum_.clear();
    notSame_.clear();
    for (std::uint32_t v : touched_) {
        vKnown_[v] = vDef_[v];
        vShape_[v] = 0;
    }
    touched_.clear();
}

/// Only that it is a cell, as before a compare of its first word with a shape's id (`needCell`).
void Baseline::needCellV(std::uint32_t v, Reg r, Label& bad)
{
    if (!known(v, kVObj))
        needCell(r, bad);
}

/// The register that holds value `v` boxed: its own, or rax, loaded.
Reg Baseline::valueReg(std::uint32_t v)
{
    const SVal& s = sval_[v];
    if (!s.isConst && s.rep == kRepTagged && s.reg >= 0)
        return Reg(s.reg);
    loadValue(v, RAX);
    return RAX;
}

/// A register whose low half is the int32 `v` (known to be one, or else `bad`): its own, or `tmp`, loaded.
Reg Baseline::i32Reg(std::uint32_t v, Reg tmp, Label* bad)
{
    const SVal& s = sval_[v];
    if (s.isConst || s.rep == kRepF64 || s.reg < 0) {
        loadI32(v, tmp, bad);
        return tmp;
    }
    if (bad && s.rep == kRepTagged && !known(v, kVInt)) {
        needInt(Reg(s.reg), *bad);
        ssaKnow(v, kVInt | kVNotCell);
    }
    return Reg(s.reg);
}

/// Where to make the boxed result of instruction `i`: its value's own register, or rax (then `ssaDef`).
Reg Baseline::defReg(std::uint32_t i) const
{
    const SVal& s = sval_[ssa_->defBase[i]];
    return s.rep == kRepTagged && s.reg >= 0 ? Reg(s.reg) : RAX;
}

/// As `ssaDef`, of a result made in `defReg`.
void Baseline::ssaDefIn(std::uint32_t i, Reg d, std::uint8_t bits)
{
    if (d == RAX) {
        ssaDef(i, bits);
        return;
    }
    const std::uint32_t v = ssa_->defBase[i];
    name_[code_->code[i].a] = v;
    vDef_[v] = bits;
    vKnown_[v] = bits;
}

void Baseline::needObjV(std::uint32_t v, Reg r, Label& bad)
{
    if (known(v, kVObj))
        return;
    needObject(r, bad);
    ssaKnow(v, kVObj);
}

/// The way out before instruction `i`, as things are now: every live register written to its slot, then the instruction
/// run in the interpreter (`scriptVmOptExit`) and the baseline code taken from there.
Label& Baseline::ssaExit(std::uint32_t i)
{
    if (exitAt_ == std::int64_t(i))
        return *exitLabel_;
    ssaExits_.push_back(SsaExit{i, name_, frame_, liveBefore_, Label{}});
    exitAt_ = i;
    exitLabel_ = &ssaExits_.back().label;
    return *exitLabel_;
}

/// Where the code goes on in the baseline code at instruction `i`, the frame written: no guard failed (exit kind 3).
Label& Baseline::ssaGoOn(std::uint32_t i)
{
    ssaExits_.push_back(SsaExit{i, name_, frame_, liveBefore_, Label{}});
    ssaExits_.back().kind = 3;
    return ssaExits_.back().label;
}

/// Instruction `i` knew nothing when this code was made (an empty cache): after the code has run a while, it makes way
/// for code made with what the baseline code has learned since (exit kind 2: nothing is marked failed). Before `i`.
void Baseline::ssaImmature(std::uint32_t i)
{
    ssaExits_.push_back(SsaExit{i, name_, frame_, liveBefore_, Label{}});
    ssaExits_.back().kind = 2;
    a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&code_->tier2Budget));
    a_.dec32(mem(RAX, 0));
    a_.jcc(CE, ssaExits_.back().label);
}

/// The instruction's result, in rax, is the value it defines (`bits`: what that is known to be).
void Baseline::ssaDef(std::uint32_t i, std::uint8_t bits)
{
    const std::uint32_t v = ssa_->defBase[i];
    if (sval_[v].rep != kRepTagged && !sval_[v].isConst) {
        // A load taken for a number by what it has made (`ssaSpecLoad`): checked once here, unboxed from then on.
        ssaExits_.push_back(SsaExit{i, name_, frame_, liveBefore_, Label{}});
        ssaExits_.back().kind = 4;
        Label& bad = ssaExits_.back().label;
        if (sval_[v].rep == kRepI32) {
            needInt(RAX, bad);
            vDef_[v] = vKnown_[v] = kVInt | kVNotCell;
            ssaDefI32(i, RAX);
        } else {
            vDef_[v] = vKnown_[v] = kVNotCell;
            const int x = defF64Reg(i);
            unboxDoubleInPlace(x, RAX, &bad);  // (the boxed value is not read again: the way out runs the load anew)
            ssaDefF64(i, x, true);
        }
        return;
    }
    name_[code_->code[i].a] = v;
    vDef_[v] = bits;
    vKnown_[v] = bits;
    storeTagged(v, RAX);
}

/// The instruction's result is the int32 in the low half of rax.
void Baseline::ssaDefI32(std::uint32_t i, Reg from)
{
    const std::uint32_t v = ssa_->defBase[i];
    name_[code_->code[i].a] = v;
    const SVal& s = sval_[v];
    if (s.reg >= 0) {
        if (Reg(s.reg) != from)
            a_.mov32(Reg(s.reg), from);
    } else if (s.slot >= 0) {
        a_.mov32(slotOf(v), from);
    }
}

/// Where to make the int32 (the double) that is the result of `i`: its value's own register, or rax (xmm0).
Reg Baseline::defI32Reg(std::uint32_t i) const
{
    const SVal& s = sval_[ssa_->defBase[i]];
    return s.rep == kRepI32 && s.reg >= 0 ? Reg(s.reg) : RAX;
}

int Baseline::defF64Reg(std::uint32_t i) const
{
    const SVal& s = sval_[ssa_->defBase[i]];
    return s.rep == kRepF64 && s.reg >= 0 ? s.reg : 0;
}

/// The instruction's result is the double in xmm`x`.
void Baseline::ssaDefF64(std::uint32_t i, int x, bool tame)
{
    const std::uint32_t v = ssa_->defBase[i];
    name_[code_->code[i].a] = v;
    // (Tame on every way that makes the value, or not at all.)
    if (!tame)
        vTame_[v] = 2;
    else if (vTame_[v] == 0)
        vTame_[v] = 1;
    const SVal& s = sval_[v];
    if (s.reg >= 0) {
        if (s.reg != x)
            a_.movaps(s.reg, x);
    } else if (s.slot >= 0) {
        a_.movsdStore(slotOf(v), x);
    }
}

/// The flags say whether the jump of block `b` is taken: both ways out.
void Baseline::ssaCondEdges(std::uint32_t b, Cond taken, bool last)
{
    const ssa::Block& bl = ssa_->blocks[b];
    const std::uint32_t s0 = bl.succs[0], s1 = bl.succs[1];
    if (s0 != s1 && ssaPlainBackEdge(b, s1)) {
        a_.jcc(taken, blockLabel_[s1]);
        ssaEdge(b, s0, last);
        return;
    }
    if (s0 != s1 && ssaPlainBackEdge(b, s0)) {
        a_.jcc(Cond(std::uint8_t(taken) ^ 1), blockLabel_[s0]);
        ssaEdge(b, s1, last);
        return;
    }
    if (s0 != s1 && ssaPlainEdge(b, s1)) {
        a_.jcc(taken, blockLabel_[s1]);
        ssaTakePlainEdge(s1);
        ssaEdge(b, s0, last);
        return;
    }
    if (s0 != s1 && ssaPlainEdge(b, s0)) {
        a_.jcc(Cond(std::uint8_t(taken) ^ 1), blockLabel_[s0]);
        ssaTakePlainEdge(s0);
        ssaEdge(b, s1, last);
        return;
    }
    const std::vector<std::uint32_t> st = frame_;
    Label yes;
    a_.jcc(taken, yes);
    ssaEdge(b, s0);
    a_.bind(yes);
    frame_ = st;
    ssaEdge(b, s1, last);
}

namespace {
Cond invert(Cond c)
{
    return Cond(std::uint8_t(c) ^ 1);
}
}  // namespace

/// The two ways out of block `b`, whose jump is taken on equality (`eqTaken`) or on the opposite; `emit` is given where to go
/// for each.
template <class Emit>
void Baseline::ssaEqualEdges(std::uint32_t b, bool eqTaken, Emit emit)
{
    const ssa::Block& bl = ssa_->blocks[b];
    const std::uint32_t se = bl.succs[eqTaken ? 1 : 0], sn = bl.succs[eqTaken ? 0 : 1];
    const bool ed = se != sn && ssaPlainEdge(b, se), nd = se != sn && ssaPlainEdge(b, sn);
    Label eq, ne;
    emit(ed ? blockLabel_[se] : eq, nd ? blockLabel_[sn] : ne);
    if (ssaFailed_)
        return;
    const std::vector<std::uint32_t> state = frame_;
    if (ed) {
        ssaTakePlainEdge(se);
    } else {
        a_.bind(eq);
        ssaEdge(b, se, nd);
    }
    frame_ = state;
    if (nd) {
        ssaTakePlainEdge(sn);
    } else {
        a_.bind(ne);
        ssaEdge(b, sn, true);
    }
}

bool Baseline::ssaBranch(std::uint32_t b, std::uint32_t i)
{
    const Ins& in = code_->code[i];
    const Op op = in.opcode();
    const ssa::Block& bl = ssa_->blocks[b];
    const bool failed = i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed);
    auto plainConst = [&](std::uint32_t v) {
        // A constant that is no number and no cell: strict (and loose, against another such) equality is equality of bits.
        if (!sval_[v].isConst)
            return false;
        const JSValue k = JSValue::raw(sval_[v].bits);
        return !k.isNumber() && !k.isCell();
    };
    switch (op) {
    case Op::JNullish: case Op::JNotNullish:
        a_.mov(RDX, valueReg(name_[in.a]));
        a_.aluI(4, RDX, -9);
        a_.cmpI(RDX, std::int32_t(kNull));
        ssaCondEdges(b, op == Op::JNullish ? CE : CNE);
        return true;
    case Op::JUndefined: case Op::JNotUndefined: case Op::JHole:
        a_.cmpI(valueReg(name_[in.a]), std::int32_t(op == Op::JHole ? kHole : kUndefined));
        ssaCondEdges(b, op == Op::JNotUndefined ? CNE : CE);
        return true;
    case Op::JTrue: case Op::JFalse: {
        const std::uint32_t v = name_[in.a];
        const bool onTrue = op == Op::JTrue;
        if (fusedAt_ == i) {
            fusedAt_ = ~0u;
            ssaCondEdges(b, onTrue ? fusedCond_ : invert(fusedCond_));
            return true;
        }
        const Reg x = valueReg(v);
        if (known(v, kVBool)) {
            a_.cmpI(x, std::int32_t(kTrue));
            ssaCondEdges(b, onTrue ? CE : CNE);
            return true;
        }
        if (known(v, kVInt)) {
            a_.test32(x, x);
            ssaCondEdges(b, onTrue ? CNE : CE);
            return true;
        }
        if (failed)
            return false;
        Label& bad = ssaExit(i);
        const std::uint32_t st = bl.succs[onTrue ? 1 : 0], sf = bl.succs[onTrue ? 0 : 1];
        const bool td = st != sf && ssaPlainEdge(b, st), fd = st != sf && ssaPlainEdge(b, sf);
        Label t, f, notCell, notInt;
        Label& T = td ? blockLabel_[st] : t;
        Label& F = fd ? blockLabel_[sf] : f;
        if (!known(v, kVNotCell)) {
            // An object is true, and a string that is not empty; a BigInt or a double is left to the interpreter.
            a_.test(x, R15);
            a_.jcc(CNE, notCell);
            a_.cmpI8(mem(x, kHdrKind), kObjectKind);
            a_.jcc(CE, T);
            a_.testI8(mem(x, 7), 0x80);
            a_.jcc(CNE, bad);
            a_.cmpI8(mem(x, kGcKind), std::uint8_t(detail::CellKind::String));
            a_.jcc(CNE, bad);
            a_.cmpI32(mem(x, kStrLength), 0);
            a_.jcc(CE, F);
            a_.jmp(T);
            a_.bind(notCell);
        }
        a_.cmpI(x, std::int32_t(kTrue));
        a_.jcc(CE, T);
        a_.cmp(x, R14);
        a_.jcc(CB, notInt);
        a_.test32(x, x);
        a_.jcc(CE, F);
        a_.jmp(T);
        a_.bind(notInt);
        a_.test(x, R14);
        a_.jcc(CNE, bad);
        // False, null or undefined.
        const std::vector<std::uint32_t> state = frame_;
        if (fd) {
            if (!ssaNextBlock(b, sf) || !td)
                a_.jmp(F);
            ssaTakePlainEdge(sf);
        } else {
            a_.bind(f);
            ssaEdge(b, sf, td);
        }
        frame_ = state;
        if (td) {
            ssaTakePlainEdge(st);
        } else {
            a_.bind(t);
            ssaEdge(b, st, true);
        }
        return true;
    }
    case Op::JStrictEq: case Op::JStrictNe: case Op::JEq: case Op::JNe: {
        const std::uint32_t va = name_[in.a], vb = name_[in.b];
        const bool eqTaken = op == Op::JStrictEq || op == Op::JEq;
        if (i < subEqBy_.size() && subEqBy_[i]) {
            // As `ssaEquals` has it: the call before answered.
            a_.cmpI(valueReg(ssa_->defBase[subEqBy_[i] - 1]), std::int32_t(kTrue));
            ssaCondEdges(b, eqTaken ? CE : CNE);
            return true;
        }
        if (bool same; ssaConstStrings(va, vb, &same)) {
            // Known now (a `typeof` taken for "number" against a name): one way out, and no test.
            ssaEdge(b, bl.succs[same == eqTaken ? 1 : 0], true);
            return true;
        }
        const bool loose = op == Op::JEq || op == Op::JNe;
        const bool pa = plainConst(va), pb = plainConst(vb);
        if (loose && (pa || pb)) {
            // Loose against null or undefined is a test for either; against a boolean it converts: not here.
            const JSValue k = JSValue::raw(sval_[pa ? va : vb].bits);
            if (!k.isNullish())
                return false;
            loadValue(pa ? vb : va, RAX);
            a_.aluI(4, RAX, -9);
            a_.cmpI(RAX, std::int32_t(kNull));
            ssaCondEdges(b, eqTaken ? CE : CNE);
            return true;
        }
        if (!pa && !pb && known(va, kVInt) && known(vb, kVInt)) {
            if (intConst(va) || intConst(vb))
                a_.aluI32(7, i32Reg(intConst(vb) ? va : vb, RAX), JSValue::raw(sval_[intConst(vb) ? vb : va].bits).asInt32());
            else
                a_.alu32(7, i32Reg(va, RAX), i32Reg(vb, RCX));
            ssaCondEdges(b, eqTaken ? CE : CNE);
            return true;
        }
        if (pa || pb) {
            a_.cmpI(valueReg(pa ? vb : va), std::int32_t(sval_[pa ? va : vb].bits));
            ssaCondEdges(b, eqTaken ? CE : CNE);
            return true;
        }
        // Strict against a constant symbol or object (a `case` of a `switch` over such constants): equal bits.
        auto sameOnly = [&](std::uint32_t v) {
            const JSValue k = sval_[v].isConst ? JSValue::raw(sval_[v].bits) : JSValue::undefined();
            return isSymbol(k) || isObject(k);
        };
        if (!loose && (sameOnly(va) || sameOnly(vb))) {
            const bool first = sameOnly(va);
            const Reg x = valueReg(first ? vb : va);
            a_.movImm(RCX, sval_[first ? va : vb].bits);
            a_.cmp(x, RCX);
            ssaCondEdges(b, eqTaken ? CE : CNE);
            return true;
        }
        std::uint32_t vt;
        std::uint64_t name;
        if (ssaTypeofConst(va, vb, &vt, &name)) {
            loadValue(vt, RAX);
            a_.movImm(RCX, name);
            a_.cmp(RAX, RCX);
            ssaCondEdges(b, eqTaken ? CE : CNE);
            return true;
        }
        if (failed && loose)
            return false;
        Label& bad = ssaExit(i);
        if (loose && !ssa_->held(i).empty()) {
            std::vector<unsigned> regs;
            ssaAddHeld(i, regs);
            ssaSync(std::move(regs), liveBefore_, std::vector<std::uint8_t>(code_->nregs, 0));
            if (ssaFailed_)
                return true;
        }
        const bool ka = intConst(va), kb = intConst(vb);
        if (ka || kb) {
            const Reg x = valueReg(ka ? vb : va);
            const std::int32_t k = JSValue::raw(sval_[ka ? va : vb].bits).asInt32();
            ssaEqualEdges(b, eqTaken, [&](Label& eq, Label& ne) { ssaEqualsInt(i, x, k, loose, bad, eq, ne); });
            return true;
        }
        if (!loose && (ssaStringConst(va) || ssaStringConst(vb))) {
            const bool second = ssaStringConst(vb);
            loadValue(second ? va : vb, RAX);
            const JSValue k = JSValue::raw(sval_[second ? vb : va].bits);
            ssaEqualEdges(b, eqTaken, [&](Label& eq, Label& ne) { ssaEqualsString(i, k, eq, ne, second ? va : vb); });
            return true;
        }
        loadValue(va, RAX);
        loadValue(vb, RCX);
        ssaEqualEdges(b, eqTaken, [&](Label& eq, Label& ne) { ssaEqualsCore(i, loose, bad, eq, ne); });
        return true;
    }
    case Op::JStrictEqI: case Op::JStrictNeI: {
        const std::uint32_t v = name_[in.a];
        const std::int32_t imm = std::int32_t(std::int16_t(in.b));
        if (known(v, kVInt)) {
            // An int32 already: the low halves compared.
            a_.aluI32(7, i32Reg(v, RAX), imm);
            ssaCondEdges(b, op == Op::JStrictEqI ? CE : CNE);
            return true;
        }
        Label& bad = ssaExit(i);
        const Reg x = valueReg(v);
        ssaEqualEdges(b, op == Op::JStrictEqI, [&](Label& eq, Label& ne) { ssaEqualsInt(i, x, imm, false, bad, eq, ne); });
        return true;
    }
    case Op::JLt: case Op::JLe: case Op::JGt: case Op::JGe: case Op::JNotLt: case Op::JNotLe: case Op::JNotGt:
    case Op::JNotGe: case Op::JLtI: case Op::JLeI: case Op::JGtI: case Op::JGeI: case Op::JNotLtI: case Op::JNotLeI:
    case Op::JNotGtI: case Op::JNotGeI: {
        const bool imm = op >= Op::JLtI && op <= Op::JNotGeI;
        const std::uint32_t va = name_[in.a], vb = imm ? ssa::kNone : name_[in.b];
        if (failed && !(known(va, kVInt) && (imm || known(vb, kVInt))))
            return false;
        Label& bad = ssaExit(i);
        ssaRelation(i, va, vb, imm ? std::int32_t(std::int16_t(in.b)) : 0, imm, bad,
                    [&](Cond c, bool last) { ssaCondEdges(b, c, last); });
        return true;
    }
    case Op::JNotGen: {
        Label away;
        const bool exits = bl.succs.size() == 1;
        Label& no = exits ? ssaExit(i) : away;
        loadValue(name_[in.a], RSI);
        loadValue(name_[in.a + 1u], RAX);
        generatorTest(RSI, RAX, code_->consts[in.b], no);
        ssaKnow(name_[in.a], kVObj);
        const std::vector<std::uint32_t> st = frame_;
        ssaEdge(b, bl.succs[0], exits);
        if (!exits) {
            a_.bind(no);
            frame_ = st;
            ssaEdge(b, bl.succs[1], true);
        }
        return true;
    }
    case Op::JNotCallee: {
        // The register holds the function this frame runs (a call of itself, run in place by `selfInline`).
        loadValue(name_[in.a], RAX);
        a_.cmp(RAX, mem(R13, kFrameFn));
        ssaCondEdges(b, CNE);
        return true;
    }
    case Op::JNotAwaited: {
        // Most often no job resumed the frame with none under it, or another job waits; the rest is asked out of line.
        Label no;
        Label& ask = coldLabels_.emplace_back();
        Label& on = coldLabels_.emplace_back();
        Label& other = coldLabels_.emplace_back();
        loadValue(name_[in.a], RSI);
        awaitedTest(RSI, no, on);
        a_.jmp(ask);
        const std::vector<int> keep = ssaLiveRegs();
        ssaStubs_.push_back([this, keep, &ask, &on, &other] {
            a_.bind(ask);
            ssaSaveRegs(keep);
            a_.mov(RDI, R12);
            a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&jitAwaited));
            a_.callC(RAX);
            ssaRestoreRegs(keep);
            a_.test32(RAX, RAX);
            a_.jcc(CNE, on);
            a_.jmp(other);
        });
        const std::vector<std::uint32_t> st = frame_;
        a_.bind(on);
        ssaEdge(b, bl.succs[0], false);
        a_.bind(no);
        a_.bind(other);
        frame_ = st;
        ssaEdge(b, bl.succs[1], true);
        return true;
    }
    case Op::JNotPairs: {
        Label no;
        ssaPairsTest(i, no);
        const std::vector<std::uint32_t> st = frame_;
        ssaEdge(b, bl.succs[0], false);
        a_.bind(no);
        frame_ = st;
        ssaEdge(b, bl.succs[1], true);
        return true;
    }
    case Op::ForInHas: {
        // A site whose object has kept its shape (else the runtime marked it, `jitForInHas`): every key is still there.
        // One that has not leaves for the baseline code, which looks.
        if (failed)
            return false;
        Label& bad = ssaExit(i);
        loadValue(name_[in.b + 1u], RCX);
        a_.cmpI(RCX, std::int32_t(kUndefined));
        a_.jcc(CE, bad);
        loadValue(name_[in.b], RAX);
        a_.mov32(RAX, mem(RAX, 0));
        a_.or_(RAX, R14);
        a_.cmp(RAX, RCX);
        a_.jcc(CNE, bad);
        ssaEdge(b, bl.succs[0], true);
        return true;
    }
    case Op::JNotArrayIter:
        a_.mov32(RAX, mem(R12, kVmGlobalEpoch));
        a_.mov32(RDX, mem(R12, kVmArrayIterEpoch));
        a_.cmp(RAX, RDX);
        ssaCondEdges(b, CNE);
        return true;
    case Op::JNotRest:
        a_.cmpI32(mem(R13, kFrameArgc), std::int32_t(restFrom(code_) + in.a));
        ssaCondEdges(b, in.a ? CNE : CA);
        return true;
    case Op::JNotScriptFn: case Op::JNotPlainIter: {
        Label no;
        loadValue(name_[in.a], RAX);
        if (op == Op::JNotScriptFn)
            scriptFnTest(RAX, no);
        else
            plainIterTest(RAX, no);
        ssaEdge(b, bl.succs[0], false);
        a_.bind(no);
        ssaEdge(b, bl.succs[1], true);
        return true;
    }
    case Op::JNotPromise: case Op::JNotBuiltin:
        loadValue(name_[in.a], RAX);
        a_.movImm(RDX, op == Op::JNotPromise ? vm_.promiseCtor.bits : vm_.builtinFor(in.b).bits);
        a_.cmp(RAX, RDX);
        ssaCondEdges(b, CNE);
        return true;
    case Op::JNotGetter: case Op::JNotSetter:
    case Op::JNotArgs: {
        // The list a spread call or `apply` hands a function run in place (`argsListTest`); else on to the call.
        const bool exits = bl.succs.size() == 1;
        const bool direct = !exits && bl.succs[0] != bl.succs[1] && ssaPlainEdge(b, bl.succs[1]);
        Label away;
        Label& no = exits ? ssaExit(i) : direct ? blockLabel_[bl.succs[1]] : away;
        if (op == Op::JNotArgs) {
            if (!getterKnown_[i]) {  // (else tested on the way into the loop)
                loadValue(name_[in.a], RAX);
                argsListTest(RAX, in.b, no);
            }
        } else if (!(op == Op::JNotGetter && getterKnown_[i])) {  // (else tested on the way into the loop)
            loadValue(name_[in.a], RAX);
            getterTest(RAX, i, no);
        }
        if (exits) {
            ssaEdge(b, bl.succs[0], true);
            return true;
        }
        if (direct) {
            ssaTakePlainEdge(bl.succs[1]);
            ssaEdge(b, bl.succs[0], true);
            return true;
        }
        const std::vector<std::uint32_t> st = frame_;
        ssaEdge(b, bl.succs[0]);
        a_.bind(no);
        frame_ = st;
        ssaEdge(b, bl.succs[1], true);
        return true;
    }
    case Op::JNotCode: {
        // The register holds a function of the code whose uid the constant names (or the constant itself, a function), and a
        // `this` it can take as it is.
        const JSValue want = code_->consts[in.b];
        const std::uint64_t uid = want.isInt32() ? std::uint64_t(want.asInt32()) : 0;
        CodeBlock* callee = want.isInt32() ? vm_.codeByUid(uid) : static_cast<JSFunction*>(asObject(want))->code;
        const std::uint32_t vf = name_[in.a], vt = name_[in.a + 1u];
        const bool exits = bl.succs.size() == 1;
        const bool direct = !exits && bl.succs[0] != bl.succs[1] && ssaPlainEdge(b, bl.succs[1]);
        Label away;
        Label& no = exits ? ssaExit(i) : direct ? blockLabel_[bl.succs[1]] : away;
        const JSValue kf = sval_[vf].isConst ? JSValue::raw(sval_[vf].bits) : JSValue::undefined();
        // A constant function of that code, or one this code made of it (a callback made for the call it is passed to, run in
        // place in the loop of the engine that calls it: `mergeInline`'s `closureOf`): nothing to test.
        bool madeHere = false;
        if (want.isInt32() && callee && vf < ssa_->values.size()) {
            const ssa::Value& sv = ssa_->values[vf];
            if (sv.kind == ssa::Value::Def && sv.at < code_->code.size()) {
                const Ins& made = code_->code[sv.at];
                madeHere = made.opcode() == Op::Closure && made.a == sv.reg && made.b < code_->children.size() &&
                           code_->children[made.b] == callee;
            }
        }
        // (Or a test made on the way into the loop, of a value read there: `LoopGuards::codes`.)
        const bool sure = (i < codeKnown_.size() && codeKnown_[i]) ||
                          (want.isInt32() ? madeHere || (isFunction(kf) && callee && static_cast<JSFunction*>(asObject(kf))->code == callee)
                                          : kf.bits == want.bits);
        if (!sure && !want.isInt32()) {
            loadValue(vf, RAX);
            a_.movImm(RDX, want.bits);
            a_.cmp(RAX, RDX);
            a_.jcc(CNE, no);
        } else if (!sure) {
            ssaCodeIs(vf, callee, uid, no);
        }
        if ((!callee || !(callee->flags & (CodeBlock::kStrict | CodeBlock::kArrow | CodeBlock::kNoThis))) &&
            !known(vt, kVObj)) {
            loadValue(vt, RAX);
            a_.test(RAX, R15);
            a_.jcc(CNE, no);
            a_.cmpI8(mem(RAX, kHdrKind), kObjectKind);
            a_.jcc(CNE, no);
        }
        if (exits) {
            ssaEdge(b, bl.succs[0], true);
            return true;
        }
        if (direct) {
            ssaTakePlainEdge(bl.succs[1]);
            ssaEdge(b, bl.succs[0], true);
            return true;
        }
        const std::vector<std::uint32_t> st = frame_;
        ssaEdge(b, bl.succs[0]);
        a_.bind(no);
        frame_ = st;
        ssaEdge(b, bl.succs[1], true);
        return true;
    }
    default:
        return false;
    }
}

/// Whether value `vf` is a function of block `callee` (or of a copy of it run now; of the code with uid `uid` when `callee`
/// is not there): to `no` if not. Clobbers rax, rcx, rdx.
void Baseline::ssaCodeIs(std::uint32_t vf, CodeBlock* callee, std::uint64_t uid, Label& no)
{
    loadValue(vf, RAX);
    // The one function of that code (or of the copy it runs now), held by this code so that no other takes its place:
    // any block that function runs is one of its own, so being that function is enough.
    Label passed;
    if (JSFunction* const one = onlyFunctionOf(callee)) {
        holdValue(toJSValue(one));
        a_.movImm(RDX, toJSValue(one).bits);
        a_.cmp(RAX, RDX);
        a_.jcc(CE, passed);
    }
    if (!known(vf, kVObj)) {
        a_.test(RAX, R15);
        a_.jcc(CNE, no);
        a_.cmpI8(mem(RAX, kHdrKind), kObjectKind);
        a_.jcc(CNE, no);
    }
    a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Function));
    a_.jcc(CNE, no);
    a_.mov(RCX, mem(RAX, kFnCode));
    if (callee) {
        // That block, or a copy of it with calls run in place that its function runs now (`mergeInline`).
        a_.test(RCX, RCX);  // (a native function has no block)
        a_.jcc(CE, no);
        a_.movImm(RDX, callee->rootUid);
        a_.cmp(RDX, mem(RCX, kCbRootUid));
    } else {
        a_.test(RCX, RCX);
        a_.jcc(CE, no);
        a_.movImm(RDX, uid);
        a_.cmp(RDX, mem(RCX, kCbUid));
    }
    a_.jcc(CNE, no);
    a_.bind(passed);
}

/// The test of `JNotCode` `j` of the function it names, of the value its register holds there, to `no` if it fails.
void Baseline::ssaCodeTest(std::uint32_t j, Label& no)
{
    const Ins& in = code_->code[j];
    const JSValue want = code_->consts[in.b];
    const std::uint32_t vf = ssaValueBefore(j, in.a);
    if (!want.isInt32()) {
        loadValue(vf, RAX);
        a_.movImm(RDX, want.bits);
        a_.cmp(RAX, RDX);
        a_.jcc(CNE, no);
        return;
    }
    const std::uint64_t uid = std::uint64_t(want.asInt32());
    ssaCodeIs(vf, vm_.codeByUid(uid), uid, no);
}

/// A native getter the entry found on a prototype (watched then), which compiled code reads in place: what
/// `ReadEntry::view` says; 0 not one.
std::uint8_t Baseline::ssaViewGetter(const PolyEntry& pe) const
{
    const Shape* s = liveShape(pe.shape);
    if (ssaOn_ < 2 || !Asm::fpMath() || pe.kind != PolyEntry::ProtoAccessor || !s || !s->proto || !pe.holder || s->isDictionary())
        return 0;
    const JSValue pair = *pe.holder->slotAt(pe.index);
    if (!pair.isCell() || isObject(pair) || !isVmCell(pair.asCell()) || kindOf(pair.asCell()) != Kind::GetterSetter)
        return 0;
    const JSValue g = reinterpret_cast<const GetterSetter*>(pair.asCell())->getter;
    if (!isFunction(g))
        return 0;
    auto* f = static_cast<JSFunction*>(asObject(g));
    if (!(f->flags & JSFunction::kNative) || otherRealm(vm_, f) || !f->rare())
        return 0;
    const FastNative native = f->rare()->native;
    const auto which = reinterpret_cast<std::intptr_t>(f->rare()->nativeData);
    std::uint8_t view = 0;
    if (native == dataViewGetterNative()) {
        view = which == 1 || which == 2 ? std::uint8_t(which) : 0;
    } else if (native == typedGetterNative()) {
        view = which == 1 ? 3 : which == 2 ? 4 : which == 3 ? 8 : 0;
    } else if (native == arrayBufferGetterNative()) {
        view = which == 0 ? 7 : 0;
    } else if (native == tableSizeNative() && tableLayout().ok) {
        const ObjClass cls = tableSizeClass(f->rare()->nativeData);
        view = cls == ObjClass::Map ? 5 : cls == ObjClass::Set ? 6 : 0;
    }
    if (!view || !vm_.watchMethod(s->proto, pe.holder))
        return 0;
    return view;
}

/// Empty when the site has found nothing, something of another kind, or has made code leave.
bool Baseline::ssaGetterRead(const PolyEntry& pe, std::uint32_t* index) const
{
    const Shape* s = liveShape(pe.shape);
    if (ssaOn_ < 2 || pe.kind != PolyEntry::ProtoAccessor || !s || !s->proto || !pe.holder || s->isDictionary())
        return false;
    const JSValue pair = *pe.holder->slotAt(pe.index);
    if (!pair.isCell() || isObject(pair) || !isVmCell(pair.asCell()) || kindOf(pair.asCell()) != Kind::GetterSetter)
        return false;
    const JSValue g = reinterpret_cast<const GetterSetter*>(pair.asCell())->getter;
    if (!isFunction(g))
        return false;
    auto* f = static_cast<JSFunction*>(asObject(g));
    const CodeBlock* c = f->code;
    if ((f->flags & JSFunction::kNative) || otherRealm(vm_, f) || !c || (c->flags & (CodeBlock::kLazy | CodeBlock::kGenerator | CodeBlock::kAsync)) ||
        c->code.size() < 3)
        return false;
    Key key = nullptr;
    Box* box = nullptr;
    const Ins* in = c->code.data();
    if (in[0].opcode() == Op::GetProp && in[0].b == 0 && in[1].opcode() == Op::Cache && in[2].opcode() == Op::Ret && in[2].a == in[0].a) {
        key = c->atoms[in[0].c];
    } else if (in[0].opcode() == Op::GetUpval && in[0].a != 0 && in[1].opcode() == Op::GetElem && in[1].b == 0 && in[1].c == in[0].a &&
               in[2].opcode() == Op::Ret && in[2].a == in[1].a && (c->flags & CodeBlock::kPrivate) && in[0].b < f->nUpvals()) {
        box = f->upvals()[in[0].b];
        if (!isSymbol(box->value) || (box->h.aux & Box::kNotConstant) || (box->h.aux & Box::kWrites) == Box::kWrites)
            return false;
        key = static_cast<Key>(box->value.asCell());
    }
    if (!key)
        return false;
    std::uint8_t attrs = 0;
    const std::int32_t at = const_cast<Shape*>(s)->indexOf(key, &attrs);
    if (at < 0 || (attrs & attr::kAccessor) || !vm_.watchMethod(s->proto, pe.holder))
        return false;
    if (box)
        vm_.watchBox(box);
    *index = std::uint32_t(at);
    return true;
}

/// Whether the property read at `i`, whose code has left for a shape its cache does not hold (it has more shapes than
/// the cache, or one the cache cannot hold), is still done in place for the shapes of the cache, with the runtime called
/// out of line for the rest (`ssaGetProp`). Nothing leaves the code there then.
bool Baseline::ssaColdRead(std::uint32_t i) const
{
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    static const bool off = std::getenv("SSA_NOCOLDREAD") != nullptr;
    if (off)
        return false;
#endif
    if (ssaOn_ < 2 || code_->code[i].opcode() != Op::GetProp || !(i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed)) ||
        sval_[ssa_->defBase[i]].isConst)
        return false;
    // Not once the place has missed its cache often (counted where `callProf` holds nothing else, `ssaGetProp`): the
    // template, which calls the runtime with less around the call, is faster there (WSL, Air).
    if (i >= code_->callProf.size() || code_->callProf[i] >= kColdReadMisses / 4)
        return false;
    const std::vector<ReadEntry> es = ssaReadEntries(i, true);
    for (const ReadEntry& e : es)
        if (e.view)
            return false;
    return !es.empty();
}

std::vector<Baseline::ReadEntry> Baseline::ssaReadEntries(std::uint32_t i, bool failedToo) const
{
    std::vector<ReadEntry> es;
    if (i + 1 >= n_ || code_->code[i + 1].opcode() != Op::Cache)
        return es;
    const std::uint16_t cacheId = code_->code[i + 1].a;
    if (cacheId == kNoCache || (!failedToo && i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed)))
        return es;
    const InlineCache& ic = code_->caches[cacheId];
    if (ic.next != 0 || (ic.holder && !(ic.validity && ic.validity->valid)) ||
        (ic.shape == 0 && code_->atoms[code_->code[i].c] == vm_.atoms.length))
        return es;
    // A method read on a string caches what `String.prototype` itself has (`stringMethodRead`): that is
    // `ssaStringProtoRead`'s, not a read of an object of that shape.
    if (ic.shape != 0 && !ic.holder && !ic.pad &&
        ((vm_.protos.string && ic.shape == vm_.protos.string->h.shape) || (vm_.protos.number && ic.shape == vm_.protos.number->h.shape)))
        return es;
    if (ic.shape != 0)
        es.push_back({ic.shape, ic.index, ic.holder, ic.validity, false});
    if (ic.pad && ic.pad <= code_->poly.size())
        for (std::uint8_t k = 0; k < code_->poly[ic.pad - 1].n; ++k) {
            const PolyEntry& e = code_->poly[ic.pad - 1].e[k];
            if (e.kind == PolyEntry::OwnData) {
                es.push_back({e.shape, e.index, nullptr, nullptr, false});
            } else if (e.kind == PolyEntry::ProtoData && e.validity && e.validity->valid) {
                es.push_back({e.shape, e.index, e.holder, e.validity, false});
            } else if (e.kind == PolyEntry::Absent && (!e.validity || e.validity->valid)) {
                es.push_back({e.shape, 0, nullptr, e.validity, true});
            } else if (std::uint32_t index = 0; ssaGetterRead(e, &index)) {
                es.push_back({e.shape, index, nullptr, nullptr, false, true});
            } else if (const std::uint8_t view = ssaViewGetter(e)) {
                es.push_back({e.shape, 0, nullptr, nullptr, false, true, view});
            } else {
                es.clear();
                return es;
            }
        }
    return es;
}

/// A constant object whose shape the way into the loop around `i` checked (`constSiteRep_`): `v`, the value it is read
/// through here, is known to have it. Nothing in such a loop changes a shape.
void Baseline::ssaConstShape(std::uint32_t i, std::uint32_t v)
{
    const std::uint32_t rep = i < constSiteRep_.size() ? constSiteRep_[i] : ssa::kNone;
    if (rep == ssa::kNone || v == ssa::kNone || !sval_[v].isConst || sval_[v].bits != sval_[rep].bits || vShape_[v])
        return;
    ssaKnow(v, kVObj, constSiteShape_[i]);
}

/// Store `i` through value `v` may be into a slot a read made on the way into the loop stands for, of another value's
/// object (`aliasChecks_`): when the two are one object, the code leaves here, before the store.
void Baseline::ssaNotSame(std::uint32_t i, std::uint32_t v)
{
    for (const auto& [at, other] : aliasChecks_) {
        if (at != i || other == v || std::find(notSame_.begin(), notSame_.end(), std::make_pair(v, other)) != notSame_.end())
            continue;
        Label& bad = ssaExit(i);
        auto in = [&](std::uint32_t o, Reg tmp) {
            const SVal& s = sval_[o];
            if (!s.isConst && s.rep == kRepTagged && s.reg >= 0)
                return Reg(s.reg);
            loadValue(o, tmp);
            return tmp;
        };
        const Reg a = in(v, RAX), b = in(other, RCX);
        a_.cmp(a, b);
        a_.jcc(CE, bad);
        notSame_.emplace_back(v, other);
    }
    exitAt_ = -1;  // (the store's own way out is made as things are then)
}

bool Baseline::ssaGetProp(std::uint32_t i)
{
    const Ins& in = code_->code[i];
    if (ssaHoisted_[i]) {
        // Read on the way into the loop (`LoopGuards::props`).
        const std::uint32_t d = ssa_->defBase[i];
        name_[in.a] = d;
        vDef_[d] = vKnown_[d] = sval_[d].rep == kRepI32   ? std::uint8_t(kVInt | kVNotCell)
                                : sval_[d].rep == kRepF64 ? std::uint8_t(kVNotCell)
                                                          : std::uint8_t(0);
        // A number out of a slot is tame (`vTame_`); so is what a way back puts in its place (`ssaTameCarries`).
        if (sval_[d].rep == kRepF64 && vTame_[d] == 0)
            vTame_[d] = 1;
        // A slot the loop stores too holds a number here: the one checked on the way in, or the one stored last round.
        if (slotCarried_[d])
            for (const LoopGuards& lg : loopGuards_)
                for (const LoopGuards::Prop& c : lg.props)
                    if (c.at == i && c.carry != ssa::kNone)
                        slotNum_.push_back({slotObj(c.obj), c.shape, c.index});
        return true;
    }
    const bool coldRead = ssaColdRead(i);
    const std::vector<ReadEntry> es = ssaReadEntries(i, coldRead);
    if (es.empty())
        return false;
    const std::uint32_t v = name_[in.b];
    ssaConstShape(i, v);
    if (coldRead) {
        // (A getter's slot read in place holds while nothing on the way to the getter has changed.)
        if (std::any_of(es.begin(), es.end(), [](const ReadEntry& e) { return e.watched; }))
            ssaEpochCheck(i);
        // The shapes of the cache in place; any other receiver, and a holder that has changed, is the runtime's, out of
        // line. What is known after holds on both ways back.
        Label& cold = coldLabels_.emplace_back();
        Label& join = coldLabels_.emplace_back();
        const std::vector<std::uint32_t> frameBefore = frame_;
        ssaColdCall(i, &helperThunk<jitGetProp>, curLiveAfter_, cold, join);
        if (ssaFailed_)
            return true;
        const std::vector<std::uint32_t> frameAfter = frame_;
        frame_ = frameBefore;
        // A miss is counted; at `kColdReadMisses` the code makes way for a compile that takes the template here.
        ssaExits_.push_back(SsaExit{i, name_, frame_, liveBefore_, Label{}});
        ssaExits_.back().kind = 2;
        Label& relearn = ssaExits_.back().label;
        Label& miss = coldLabels_.emplace_back();
        ssaStubs_.push_back([this, i, &miss, &cold, &relearn] {
            a_.bind(miss);
            a_.movImm(RCX, reinterpret_cast<std::uint64_t>(&code_->callProf[i]));
            a_.mov32(RDX, mem(RCX, 0));
            a_.aluI32(0, RDX, 1);
            a_.mov32(mem(RCX, 0), RDX);
            a_.aluI32(7, RDX, std::int32_t(kColdReadMisses));
            a_.jcc(CE, relearn);
            a_.jmp(cold);
        });
        const Reg o = valueReg(v), d = defReg(i);
        if (!known(v, kVObj)) {
            a_.test(o, R15);
            a_.jcc(CNE, cold);
        }
        std::vector<Label> at(es.size());
        Label done;
        for (std::size_t k = 0; k < es.size(); ++k) {
            a_.cmpI32(mem(o, 0), std::int32_t(es[k].shape));
            a_.jcc(CE, at[k]);
        }
        a_.jmp(miss);
        for (std::size_t k = 0; k < es.size(); ++k) {
            a_.bind(at[k]);
            const ReadEntry& e = es[k];
            if (e.holder || (e.absent && e.validity)) {
                hold(e.validity);
                a_.movImm(RCX, reinterpret_cast<std::uint64_t>(e.validity));
                a_.cmpI32(mem(RCX, kValidityValid), 0);
                a_.jcc(CE, cold);
            }
            if (e.absent) {
                a_.movImm(d, kUndefined);
            } else if (e.holder) {
                holderRead(e.holder, e.index);
                if (d != RAX)
                    a_.mov(d, RAX);
            } else {
                a_.mov(d, slotMem(e.shape, e.index, o));
            }
            if (k + 1 < es.size())
                a_.jmp(done);
        }
        a_.bind(done);
        ssaDefIn(i, d, 0);
        a_.bind(join);
        frame_ = frameAfter;
        ssaForgetShapes();
        return true;
    }
    if (const std::uint32_t d = ssa_->defBase[i]; sval_[d].isConst) {
        // A method that stays as it is: what is left is the test that the receiver still inherits it.
        Label& bad = ssaExit(i);
        bool shapeKnown = false;
        for (const ReadEntry& e : es)
            shapeKnown = shapeKnown || (vShape_[v] && vShape_[v] == e.shape);
        if (!shapeKnown) {
            const Reg o = valueReg(v);
            needCellV(v, o, bad);
            Label ok;
            for (std::size_t k = 0; k < es.size(); ++k) {
                a_.cmpI32(mem(o, 0), std::int32_t(es[k].shape));
                if (k + 1 < es.size())
                    a_.jcc(CE, ok);
                else
                    a_.jcc(CNE, bad);
            }
            a_.bind(ok);
            ssaKnow(v, kVObj, es.size() == 1 ? es[0].shape : 0);
        }
        ssaEpochCheck(i);
        name_[in.a] = d;
        return true;
    }
    Label& bad = ssaExit(i);
    const Reg o = valueReg(v), d = defReg(i);
    needCellV(v, o, bad);
    for (const ReadEntry& e : es)
        if (e.watched) {
            ssaEpochCheck(i);
            break;
        }
    std::vector<std::size_t> emit;
    if (vShape_[v]) {
        for (std::size_t k = 0; k < es.size() && emit.empty(); ++k)
            if (es[k].shape == vShape_[v])
                emit.push_back(k);
        if (emit.empty())
            return false;  // known to be of a shape the site has not seen
    } else {
        for (std::size_t k = 0; k < es.size(); ++k)
            emit.push_back(k);
    }
    std::vector<Label> at(es.size());
    Label done;
    if (!vShape_[v]) {
        for (std::size_t n = 0; n + 1 < emit.size(); ++n) {
            a_.cmpI32(mem(o, 0), std::int32_t(es[emit[n]].shape));
            a_.jcc(CE, at[emit[n]]);
        }
        a_.cmpI32(mem(o, 0), std::int32_t(es[emit.back()].shape));
        a_.jcc(CNE, bad);
        std::rotate(emit.begin(), emit.end() - 1, emit.end());  // the last test falls into its own
    }
    for (std::size_t n = 0; n < emit.size(); ++n) {
        const std::size_t k = emit[n];
        a_.bind(at[k]);
        const ReadEntry& e = es[k];
        if (e.holder || (e.absent && e.validity)) {
            hold(e.validity);
            a_.movImm(RCX, reinterpret_cast<std::uint64_t>(e.validity));
            a_.cmpI32(mem(RCX, kValidityValid), 0);
            a_.jcc(CE, bad);
        }
        if (e.view == 8) {
            // A typed array's buffer once it has one; the runtime makes it.
            a_.cmpI8(mem(o, kHdrCls), std::uint8_t(ObjClass::TypedArray));
            a_.jcc(CNE, bad);
            a_.mov(RCX, mem(o, kTypedBuffer));
            a_.test(RCX, R15);
            a_.jcc(CNE, bad);
            a_.mov(d, RCX);
        } else if (e.view == 7) {
            // An ArrayBuffer's size (none once it is detached); not a SharedArrayBuffer, which this getter refuses.
            a_.cmpI8(mem(o, kHdrCls), std::uint8_t(ObjClass::ArrayBuffer));
            a_.jcc(CNE, bad);
            a_.testI8(mem(o, kHdrFlags), cellflags::kHasRare);
            a_.jcc(CE, bad);
            a_.mov(RSI, mem(o, kObjSlots));
            a_.mov(RSI, mem(RSI, -16));
            a_.mov(RSI, mem(RSI, kRareExt));  // the BufferState
            a_.cmpI8(mem(RSI, kBufferShared), 0);
            a_.jcc(CNE, bad);
            a_.mov(RCX, mem(RSI, kBufferSize));
            a_.movImm(RDX, 0x7FFFFFFFu);
            a_.cmp(RCX, RDX);
            a_.jcc(CA, bad);  // past int32
            a_.mov32(d, RCX);
            a_.or_(d, R14);
        } else if (e.view >= 5) {
            // A Map's or a Set's size: the entries its state has had, less the deleted ones. The state is in the cell after
            // the slots in place, or on the side (`Rare::ext`).
            const TableLayout tl = tableLayout();
            Label have;
            a_.cmpI8(mem(o, kHdrCls), std::uint8_t(e.view == 5 ? ObjClass::Map : ObjClass::Set));
            a_.jcc(CNE, bad);
            a_.movzx8(RSI, mem(o, kHdrAux));
            a_.shiftI(4, RSI, 3);
            a_.alu(0, RSI, o);
            a_.aluI(0, RSI, std::int32_t(JSObject::kHeaderBytes));
            a_.testI8(mem(o, kHdrFlags), cellflags::kHasRare);
            a_.jcc(CE, have);
            a_.mov(RDX, mem(o, kObjSlots));
            a_.mov(RDX, mem(RDX, -16));
            a_.mov(RDX, mem(RDX, kRareExt));
            a_.test(RDX, RDX);
            a_.jcc(CE, have);
            a_.mov(RSI, RDX);
            a_.bind(have);
            a_.mov(RCX, mem(RSI, tl.entries + 8));
            a_.alu(5, RCX, mem(RSI, tl.entries));
            a_.shiftI(5, RCX, 5);
            a_.alu32(5, RCX, mem(RSI, tl.dead));
            a_.test32(RCX, RCX);
            a_.jcc(CS, bad);  // past int32
            a_.mov32(d, RCX);
            a_.or_(d, R14);
        } else if (e.view >= 3) {
            a_.cmpI8(mem(o, kHdrCls), std::uint8_t(ObjClass::TypedArray));
            a_.jcc(CNE, bad);
            if (e.view == 3) {
                // The elements it has now (none when it is out of bounds), times their size.
                a_.movzx8(RCX, mem(o, kTypedKind));
                a_.movImm(RSI, reinterpret_cast<std::uint64_t>(&kElemSize[0]));
                a_.mov32(RSI, mem(RSI, RCX, 4));
                a_.mov32(RCX, mem(o, kTypedLength));
                a_.imul32(RCX, RSI);
            } else {
                // In bounds when it has elements or its bytes are its own (no buffer yet); else the runtime says.
                Label inBounds;
                a_.mov32(RCX, mem(o, kTypedByteOffset));
                a_.cmpI32(mem(o, kTypedLength), 0);
                a_.jcc(CNE, inBounds);
                a_.mov(RSI, mem(o, kTypedBuffer));
                a_.movImm(RDX, kUndefined);
                a_.cmp(RSI, RDX);
                a_.jcc(CNE, bad);
                a_.bind(inBounds);
            }
            a_.test32(RCX, RCX);
            a_.jcc(CS, bad);  // past int32
            a_.mov32(d, RCX);
            a_.or_(d, R14);
        } else if (e.view) {
            // A DataView that does not follow its buffer's size, on a buffer that is there and holds it.
            a_.cmpI8(mem(o, kHdrCls), std::uint8_t(ObjClass::DataView));
            a_.jcc(CNE, bad);
            a_.testI8(mem(o, kHdrFlags), cellflags::kHasRare);
            a_.jcc(CE, bad);
            a_.mov(RSI, mem(o, kObjSlots));
            a_.mov(RSI, mem(RSI, -16));
            a_.mov(RSI, mem(RSI, kRareExt));
            a_.cmpI8(mem(RSI, kViewTracking), 0);
            a_.jcc(CNE, bad);
            a_.mov(RDX, mem(RSI, kViewBuffer));
            a_.test(RDX, R15);
            a_.jcc(CNE, bad);
            a_.mov(RDX, mem(RDX, kObjSlots));
            a_.mov(RDX, mem(RDX, -16));
            a_.mov(RDX, mem(RDX, kRareExt));
            a_.cmpI8(mem(RDX, kBufferDetached), 0);
            a_.jcc(CNE, bad);
            a_.mov32(RCX, mem(RSI, kViewLength));
            a_.mov32(RSI, mem(RSI, kViewOffset));
            a_.alu(0, RCX, RSI);
            a_.alu(7, RCX, mem(RDX, kBufferSize));
            a_.jcc(CA, bad);
            if (e.view == 1)
                a_.alu(5, RCX, RSI);
            else
                a_.mov(RCX, RSI);
            a_.test32(RCX, RCX);
            a_.jcc(CS, bad);  // past int32
            a_.mov32(d, RCX);
            a_.or_(d, R14);
        } else if (e.absent) {
            a_.movImm(d, kUndefined);
        } else if (e.holder) {
            holderRead(e.holder, e.index);
            if (d != RAX)
                a_.mov(d, RAX);
        } else {
            a_.mov(d, slotMem(e.shape, e.index, o));
        }
        if (n + 1 < emit.size())
            a_.jmp(done);
    }
    a_.bind(done);
    ssaKnow(v, kVObj, emit.size() == 1 ? es[emit[0]].shape : 0);
    ssaDefIn(i, d, 0);
    // A slot of the object itself read as a number (the result's representation tested it): it holds no cell until
    // something stores one (`slotNum_`).
    if (emit.size() == 1 && d == RAX && sval_[ssa_->defBase[i]].rep != kRepTagged && !sval_[ssa_->defBase[i]].isConst) {
        const ReadEntry& e = es[emit[0]];
        if (!e.absent && !e.holder && !e.view)
            slotNum_.push_back({slotObj(v), e.shape, e.index});
    }
    return true;
}

bool Baseline::ssaPutProp(std::uint32_t i, const ssa::Bits& liveAfter)
{
    const Ins& in = code_->code[i];
    if (!ssaPutFast(i))
        return false;
    const InlineCache& ic = code_->caches[code_->code[i + 1].a];
    const std::uint32_t v = name_[in.a];
    ssaConstShape(i, v);
    if (!aliasChecks_.empty())
        ssaNotSame(i, v);
    // The shapes the site has stored under, and the slot of each.
    std::vector<std::pair<std::uint32_t, std::uint32_t>> es{{ic.shape, ic.index}};
    if (ic.pad)
        for (std::uint8_t k = 0; k < code_->poly[ic.pad - 1].n; ++k)
            es.emplace_back(code_->poly[ic.pad - 1].e[k].shape, code_->poly[ic.pad - 1].e[k].index);
    if (vShape_[v]) {
        // Known to have one of them: that one only.
        auto it = std::find_if(es.begin(), es.end(), [&](const auto& e) { return e.first == vShape_[v]; });
        if (it == es.end())
            return false;
        es = {*it};
    }
    const std::uint32_t one = es.size() == 1 ? es[0].first : 0;
    // The slot, for an object of one of the shapes (else `bad`): of the one shape, or (several) its address in rdx.
    auto place = [&](Reg o, Label& bad) -> Mem {
        if (one) {
            if (!vShape_[v]) {
                a_.cmpI32(mem(o, 0), std::int32_t(one));
                a_.jcc(CNE, bad);
            }
            return slotMem(one, es[0].second, o);
        }
        Label have;
        for (std::size_t k = 0; k < es.size(); ++k) {
            Label next;
            a_.cmpI32(mem(o, 0), std::int32_t(es[k].first));
            a_.jcc(CNE, k + 1 == es.size() ? bad : next);
            a_.lea(RDX, slotMem(es[k].first, es[k].second, o));
            if (k + 1 < es.size())
                a_.jmp(have);
            a_.bind(next);
        }
        a_.bind(have);
        return mem(RDX, 0);
    };
    const std::uint32_t x = name_[in.c];
    const bool number = !mayBeCell(x) && (sval_[x].rep != kRepTagged ||
                                          (sval_[x].isConst && JSValue::raw(sval_[x].bits).isNumber()));
    if (!one && !number)
        return false;  // (several shapes: numbers only, as `ssaNative` planned)
    if (!number) {
        slotNum_.clear();  // (whichever object this one is)
        // A value that may be a cell (most likely over another): every live value gets an owner, the old one goes here.
        ssaSync({}, liveAfter, std::vector<std::uint8_t>(code_->nregs, 0));
        if (ssaFailed_)
            return true;
        Label& bad = ssaExit(i);
        const Reg o = valueReg(v);
        needCellV(v, o, bad);
        const Mem slot = place(o, bad);
        ssaKnow(v, kVObj, one);
        loadValue(x, RCX);
        a_.mov(slot, RCX);
        return true;
    }
    const Reg o = valueReg(v);
    Label& bad = ssaExit(i);
    needCellV(v, o, bad);
    if (one && !vShape_[v]) {
        a_.cmpI32(mem(o, 0), std::int32_t(one));
        a_.jcc(CNE, bad);
    }
    // A slot that holds a number already (read as one, or stored into, since the last thing that could store a cell
    // there): nothing to let go of, whether the object is young or old.
    if (one) {
        const std::array<std::uint32_t, 3> key{slotObj(v), one, es[0].second};
        if (std::find(slotNum_.begin(), slotNum_.end(), key) != slotNum_.end()) {
            const Mem slot = slotMem(one, es[0].second, o);
            loadValue(x, RCX);
            a_.mov(slot, RCX);
            ssaKnow(v, kVObj, one);
            return true;
        }
    }
    // An old value that is a cell is let go of, which may free what a live value borrows: the runtime's store, out of
    // line, after every live value has an owner. Anything else (a number over a number) is stored here, with no sync.
    Label& cold = coldLabels_.emplace_back();
    Label& join = coldLabels_.emplace_back();
    const std::vector<std::uint32_t> frameBefore = frame_;
    ssaColdCall(i, &helperThunk<jitPutProp>, liveAfter, cold, join);
    if (ssaFailed_)
        return true;
    const std::vector<std::uint32_t> frameAfter = frame_;
    frame_ = frameBefore;
    const Mem slot = one ? slotMem(one, es[0].second, o) : place(o, bad);
    loadValue(x, RCX);
    a_.mov(slot, RCX);
    a_.bind(join);
    frame_ = frameAfter;  // the runtime's store over a data property of that shape changes no shape
    ssaKnow(v, kVObj, one);
    if (one)
        slotNum_.push_back({slotObj(v), one, es[0].second});
    return true;
}

/// Whether `new` instruction `i` can be made in place (`SsaNew`): its constructor, as the register's last global or upvalue
/// read found it, is a plain function whose body stores arguments or constants into new properties of `this` (each an
/// add its cache saw, into an inline slot) and returns undefined.
/// `of`: only the object `new` of that function makes, whose code then runs as it is.
bool Baseline::ssaNewPlan(std::uint32_t i, SsaNew* out, JSFunction* of)
{
    const Ins& in = code_->code[i];
    // `NewThis`: only the object (the constructor's body follows in the code).
    const bool thisOnly = of || in.opcode() == Op::NewThis;
    if (ssaOn_ < 2 || (in.opcode() != Op::New && !thisOnly) || (!of && i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed)))
        return false;
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    static const bool noNew = std::getenv("SSA_NONEW") != nullptr;
    if (noNew)
        return false;
#endif
    JSValue known = of ? toJSValue(of) : guessBefore(i, in.b);
    if (!isFunction(known) && thisOnly)
        known = checkedBefore(i, in.b);
    if (!isFunction(known))
        return false;
    auto* f = static_cast<JSFunction*>(asObject(known));
    if ((f->flags & JSFunction::kNative) || otherRealm(vm_, f) || !vm_.prototypeAt2(f))
        return false;
    CodeBlock* C = f->code;
    if (!C || !C->constructor ||
        (C->flags & (CodeBlock::kLazy | CodeBlock::kGenerator | CodeBlock::kAsync | CodeBlock::kAsyncGen |
                     (thisOnly || (C->flags & CodeBlock::kImplicit) ? 0 : CodeBlock::kNeedsArgs | CodeBlock::kArgCount | CodeBlock::kRestRegs))))
        return false;
    // A base class's constructor, or a derived one whose parent is such. A class's field initialiser is fixed when the class
    // is made: undefined (the call of it jumped over), or one that only defines fields as constants, which is taken in too.
    const JSValue pv = *f->slotAt(2);
    if (!isObject(pv))
        return false;
    vm_.settleSlots(f, vm_.rootShapeFor(asObject(pv), 3)->base);
    const Shape* root = vm_.rootShapeFor(asObject(pv), 3);
    SsaNew p;
    p.fn = known;
    p.proto = pv;
    p.fnShape = f->h.shape;
    p.aux = newSlotsOf(C, root);
    p.shape = vm_.rootShapeFor(asObject(pv), p.aux)->id;
    if (!canAllocObject(p.aux))
        return false;
    if (thisOnly) {
        if (out)
            *out = std::move(p);
        return true;
    }
    // What a register of a body walked holds, as far as the plan follows it.
    struct RV
    {
        enum Kind : std::uint8_t { None, Const, Arg, Own, This, Self, Key, Super, Field } k = None;
        JSValue c = JSValue::undefined();  ///< Const
        int arg = -1;                      ///< Arg: the argument of `new` (0-based)
        JSValue* own = nullptr;            ///< Own: a data property of the constructor itself
        const void* key = nullptr;         ///< Key: a private name
        JSFunction* fn = nullptr;          ///< Super: the parent constructor
    };
    auto constOf = [](const CodeBlock* of, const Ins& x) {
        return x.opcode() == Op::LoadK     ? of->consts[x.kIndex()]
             : x.opcode() == Op::LoadUndef ? JSValue::undefined() : x.opcode() == Op::LoadNull ? JSValue::null()
             : x.opcode() == Op::LoadInt   ? JSValue::int32(x.imm()) : JSValue::boolean(x.opcode() == Op::LoadTrue);
    };
    // `this.#x = v` (`define`: the initialiser's `#x = v`) at the index the site found, the shape as it was.
    auto privateStore = [&](const CodeBlock* B, std::uint32_t j, const void* key, bool define, const SsaNew::Store& st) {
        const PrivateCache* const found = B->privCacheAt(j);
        if (!key || !found)
            return false;
        const PrivateCache& pc = *found;
        if (pc.key != key || pc.shape != p.shape || pc.index >= p.aux || (define ? pc.next == 0 : pc.next != 0))
            return false;
        SsaNew::Store s = st;
        s.index = pc.index;
        p.stores.push_back(s);
        if (define)
            p.shape = pc.next;
        return true;
    };
    // What a store site of `B` has learned for objects of the shape the plan has reached: an add (`next` the shape after)
    // or a write over a property the object has (`next` 0). Its inline cache, or (a site that has seen objects of other
    // classes too, a parent's constructor run for them) an entry of its PolyCache.
    struct StoreAt
    {
        std::uint32_t index = 0, next = 0;
        ValidityCell* validity = nullptr;
    };
    auto storeAt = [&](const CodeBlock* B, std::uint32_t j, StoreAt* at) {
        if (j + 1 >= B->code.size() || B->code[j + 1].opcode() != Op::Cache)
            return false;
        const std::uint16_t cacheId = B->code[j + 1].a;
        if (cacheId == kNoCache || cacheId >= B->caches.size())
            return false;
        const InlineCache& ic = B->caches[cacheId];
        if (ic.shape == p.shape && !ic.holder) {
            *at = StoreAt{ic.index, ic.next, ic.validity};
        } else {
            if (!ic.pad || ic.pad > B->poly.size())
                return false;
            const PolyCache& pc = B->poly[ic.pad - 1];
            const PolyEntry* found = nullptr;
            for (std::uint8_t k = 0; k < pc.n && !found; ++k)
                if (pc.e[k].shape == p.shape && !pc.e[k].holder &&
                    (pc.e[k].kind == PolyEntry::Add || pc.e[k].kind == PolyEntry::Write))
                    found = &pc.e[k];
            if (!found)
                return false;
            *at = StoreAt{found->index, found->kind == PolyEntry::Add ? found->next : 0u, found->validity};
        }
        if (at->index >= p.aux)
            return false;
        if (at->validity) {
            if (!at->validity->valid)
                return false;
            p.cells.push_back(at->validity);
        }
        return true;
    };
    // An upvalue of `g` that holds `g` itself: checked to hold it when the code runs. Only the constructor of `new` has its
    // shape checked, so only its own properties are read through it (`top`).
    auto selfBox = [&](const Box* box, JSFunction* g, bool top) {
        if (top)
            p.selfBoxes.push_back(box);
        else
            p.keyBoxes.emplace_back(box, toJSValue(g).bits);
    };
    // The field initialiser `fieldFn` of class `g`, run on the object being made: private names read from its upvalues,
    // constants defined as fields of `this`, then `return undefined`.
    auto takeFields = [&](JSFunction* fieldFn, JSFunction* g, bool top) {
        const CodeBlock* F = fieldFn->code;
        std::vector<RV> fr(F->nregs);
        for (std::uint32_t j = 0; j < F->code.size(); j = opt::nextOf(*F, j)) {
            const Ins& fi = F->code[j];
            switch (fi.opcode()) {
            case Op::Nop:
                break;
            case Op::GetUpval: {
                if (fi.a == 0 || fi.a >= F->nregs || fi.b >= fieldFn->nUpvals())
                    return false;
                const Box* box = reinterpret_cast<Box*>(fieldFn->upvals()[fi.b]);
                if (!box->value.isCell())
                    return false;
                fr[fi.a] = RV{};
                if (box->value.bits == toJSValue(g).bits) {
                    // The class itself (`color = Light.defaultColor`): the box checked to hold it.
                    selfBox(box, g, top);
                    fr[fi.a].k = RV::Self;
                    break;
                }
                fr[fi.a].k = RV::Key;
                fr[fi.a].key = box->value.asCell();
                p.keyBoxes.emplace_back(box, box->value.bits);
                break;
            }
            case Op::GetProp: case Op::GetElem: {
                // A static field of the class (`Light.defaultColor`, `Light.#defaultColor`): its slot in the class, read
                // when stored (the class's shape is checked).
                const bool priv = fi.opcode() == Op::GetElem;
                if (!top || fi.a == 0 || fi.a >= F->nregs || fi.b >= F->nregs || fr[fi.b].k != RV::Self ||
                    (priv && (fi.c >= F->nregs || fr[fi.c].k != RV::Key)))
                    return false;
                std::uint8_t attrs = 0;
                JSValue* slot = priv ? g->findOwn(vm_, reinterpret_cast<CellPtr>(const_cast<void*>(fr[fi.c].key)), &attrs)
                                     : g->findOwn(vm_, F->atoms[fi.c], &attrs);
                if (!slot || (attrs & attr::kAccessor))
                    return false;
                fr[fi.a] = RV{};
                fr[fi.a].k = RV::Own;
                fr[fi.a].own = slot;
                break;
            }
            case Op::LoadK: case Op::LoadUndef: case Op::LoadNull: case Op::LoadTrue: case Op::LoadFalse: case Op::LoadInt:
                if (fi.a == 0 || fi.a >= F->nregs)
                    return false;
                fr[fi.a] = RV{};
                fr[fi.a].k = RV::Const;
                fr[fi.a].c = constOf(F, fi);
                break;
            case Op::DefPrivate: case Op::DefPrivMethod: {
                // A constant, or (a private method) the function an upvalue holds, checked to hold it when the code runs.
                if (fi.a != 0 || fi.b >= F->nregs || fi.c >= F->nregs || fr[fi.b].k != RV::Key)
                    return false;
                JSValue v;
                if (fr[fi.c].k == RV::Const)
                    v = fr[fi.c].c;
                else if (fi.opcode() == Op::DefPrivMethod && fr[fi.c].k == RV::Key &&
                         isFunction(JSValue::cell(reinterpret_cast<CellPtr>(const_cast<void*>(fr[fi.c].key)))))
                    v = JSValue::cell(reinterpret_cast<CellPtr>(const_cast<void*>(fr[fi.c].key)));
                else
                    return false;
                if (!privateStore(F, j, fr[fi.b].key, true, SsaNew::Store{0, -1, v}))
                    return false;
                break;
            }
            case Op::InitProp: {
                // A public field: added as the site found it.
                StoreAt at;
                if (fi.a != 0 || fi.c >= F->nregs || (fr[fi.c].k != RV::Const && fr[fi.c].k != RV::Own) ||
                    !storeAt(F, j, &at) || at.next == 0)
                    return false;
                if (fr[fi.c].k == RV::Own)
                    p.stores.push_back(SsaNew::Store{at.index, -2, JSValue::undefined(), fr[fi.c].own});
                else
                    p.stores.push_back(SsaNew::Store{at.index, -1, fr[fi.c].c});
                p.shape = at.next;
                break;
            }
            case Op::Ret:
                return fi.a < F->nregs && fr[fi.a].k == RV::Const && fr[fi.a].c.isUndefined();
            default:
                return false;
            }
        }
        return false;
    };
    // The value a register holds at a store: a constant, an argument of `new`, or a static field.
    auto valueOf = [](const RV& v, SsaNew::Store* st) {
        if (v.k == RV::Own)
            *st = SsaNew::Store{0, -2, JSValue::undefined(), v.own};
        else if (v.k == RV::Const)
            *st = SsaNew::Store{0, -1, v.c};
        else if (v.k == RV::Arg)
            *st = SsaNew::Store{0, v.arg, JSValue::undefined()};
        else
            return false;
        return true;
    };
    // The body of constructor `g` run on the object being made, its parameters `args` (undefined past them). A derived
    // class's (only the constructor of `new` itself, whose shape, and so whose parent, is checked) calls `super(...)`:
    // the parent's body is walked in turn, that of a base class.
    auto walk = [&](auto& self, JSFunction* g, const RV* args, unsigned nargs, bool top) -> bool {
        CodeBlock* B = g->code;
        const bool derived = (B->flags & CodeBlock::kDerived) != 0;
        JSFunction* fieldFn = nullptr;
        if ((B->flags & CodeBlock::kClassConstructor) && g->rare() && isFunction(g->rare()->fieldInit)) {
            fieldFn = static_cast<JSFunction*>(asObject(g->rare()->fieldInit));
            if ((fieldFn->flags & JSFunction::kNative) || otherRealm(vm_, fieldFn) || !fieldFn->code || (fieldFn->code->flags & CodeBlock::kLazy))
                return false;
        }
        std::vector<RV> r(B->nregs);
        if (B->nregs == 0)
            return false;
        r[0].k = RV::This;
        for (unsigned k = 1; k <= B->nparams && k < B->nregs; ++k) {
            if (k - 1 < nargs) {
                r[k] = args[k - 1];
            } else {
                r[k].k = RV::Const;
                r[k].c = JSValue::undefined();
            }
        }
        bool fieldsTaken = false;
        auto reg = [&](unsigned x) { return x < B->nregs; };
        std::int64_t jumpTo = -1;
        for (std::uint32_t j = 0; j < B->code.size();
             j = jumpTo >= 0 ? std::uint32_t(std::exchange(jumpTo, -1)) : opt::nextOf(*B, j)) {
            const Ins& ci = B->code[j];
            switch (ci.opcode()) {
            case Op::Nop:
                break;
            case Op::FieldInit:  // the field initialiser, or undefined
                if (!(B->flags & CodeBlock::kClassConstructor) || ci.a == 0 || !reg(ci.a))
                    return false;
                r[ci.a] = RV{};
                if (fieldFn) {
                    r[ci.a].k = RV::Field;
                    break;
                }
                r[ci.a].k = RV::Const;
                break;
            case Op::JUndefined: {
                if (!reg(ci.a))
                    return false;
                if (r[ci.a].k == RV::Field)
                    break;  // a function: on to its call
                const std::int64_t t = opt::jumpTarget(*B, j);
                if (r[ci.a].k != RV::Const || !r[ci.a].c.isUndefined() || t <= std::int64_t(j))
                    return false;
                jumpTo = t;
                break;
            }
            case Op::Mov:
                // A copy: of `this` (into a call's window, or back into `this` after `super()`), an argument, a constant.
                if (!reg(ci.a) || !reg(ci.b) || r[ci.b].k == RV::None || (ci.a == 0 && r[ci.b].k != RV::This))
                    return false;
                r[ci.a] = r[ci.b];
                break;
            case Op::Call:
                if (!fieldFn || fieldsTaken || ci.a == 0 || !reg(ci.a) || !reg(ci.b + 1u) || r[ci.b].k != RV::Field ||
                    ci.c != 0 || r[ci.b + 1].k != RV::This || !takeFields(fieldFn, g, top))
                    return false;
                fieldsTaken = true;
                r[ci.a] = RV{};
                r[ci.a].k = RV::Const;  // its result: undefined
                break;
            case Op::PutElem: {
                // `this.#x = v` over a field the initialiser defined.
                if (!reg(ci.a) || !reg(ci.b) || !reg(ci.c) || r[ci.a].k != RV::This || r[ci.b].k != RV::Key)
                    return false;
                SsaNew::Store st{};
                if (!valueOf(r[ci.c], &st) || !privateStore(B, j, r[ci.b].key, false, st))
                    return false;
                break;
            }
            case Op::GetUpval: {
                // The class itself (its own name in its methods), or a private name: the box checked to hold it.
                if (ci.a == 0 || !reg(ci.a) || ci.b >= g->nUpvals())
                    return false;
                const Box* box = reinterpret_cast<Box*>(g->upvals()[ci.b]);
                r[ci.a] = RV{};
                if (box->value.bits != toJSValue(g).bits) {
                    if (!(B->flags & CodeBlock::kPrivate) || !box->value.isCell())
                        return false;
                    r[ci.a].k = RV::Key;
                    r[ci.a].key = box->value.asCell();
                    p.keyBoxes.emplace_back(box, box->value.bits);
                    break;
                }
                r[ci.a].k = RV::Self;
                selfBox(box, g, top);
                break;
            }
            case Op::GetProp: {
                // A data property of the constructor itself, read when it is stored (its shape is checked).
                if (!top || ci.a == 0 || !reg(ci.a) || !reg(ci.b) || r[ci.b].k != RV::Self)
                    return false;
                std::uint8_t attrs = 0;
                JSValue* slot = g->findOwn(vm_, B->atoms[ci.c], &attrs);
                if (!slot || (attrs & attr::kAccessor))
                    return false;
                r[ci.a] = RV{};
                r[ci.a].k = RV::Own;
                r[ci.a].own = slot;
                break;
            }
            case Op::LoadK: case Op::LoadUndef: case Op::LoadNull: case Op::LoadTrue: case Op::LoadFalse: case Op::LoadInt:
                if (ci.a == 0 || !reg(ci.a))
                    return false;
                r[ci.a] = RV{};
                r[ci.a].k = RV::Const;
                r[ci.a].c = constOf(B, ci);
                break;
            case Op::PutProp: {
                // An add, or (after a field initialiser) a store over a field the object has.
                StoreAt at;
                SsaNew::Store st{};
                if (!reg(ci.a) || r[ci.a].k != RV::This || !reg(ci.c) || !valueOf(r[ci.c], &st) || !storeAt(B, j, &at) ||
                    (at.next == 0 && !fieldsTaken))
                    return false;
                st.index = at.index;
                p.stores.push_back(st);
                if (at.next)
                    p.shape = at.next;
                break;
            }
            case Op::GetSuperCtor: {
                // The parent: fixed by the shape of the constructor, which is checked. A base class's constructor of
                // script, written out (an implicit one runs another).
                if (!top || !derived || ci.a == 0 || !reg(ci.a))
                    return false;
                JSObject* sp = g->proto(vm_);
                if (!sp || sp->cls() != ObjClass::Function)
                    return false;
                auto* sf = static_cast<JSFunction*>(sp);
                const CodeBlock* SC = sf->code;
                if ((sf->flags & JSFunction::kNative) || otherRealm(vm_, sf) || !SC || !SC->constructor ||
                    (SC->flags & (CodeBlock::kLazy | CodeBlock::kGenerator | CodeBlock::kAsync | CodeBlock::kAsyncGen |
                                  CodeBlock::kDerived | CodeBlock::kImplicit | CodeBlock::kNeedsArgs | CodeBlock::kArgCount | CodeBlock::kRestRegs)))
                    return false;
                r[ci.a] = RV{};
                r[ci.a].k = RV::Super;
                r[ci.a].fn = sf;
                break;
            }
            case Op::FreshThisIfBound:  // `super()` not yet called: nothing
                if (!reg(ci.b) || r[ci.b].k != RV::Const || r[ci.b].c == JSValue::boolean(true))
                    return false;
                break;
            case Op::CheckUnbound:
                if (!reg(ci.a) || r[ci.a].k != RV::Const || r[ci.a].c == JSValue::boolean(true))
                    return false;
                break;
            case Op::CheckBound:
                if (!reg(ci.a) || r[ci.a].k != RV::Const || r[ci.a].c != JSValue::boolean(true))
                    return false;
                break;
            case Op::SuperCall: {
                // `super(...)`: the parent's body on the same object, with the arguments of the window.
                if (!derived || ci.a == 0 || !reg(ci.a) || !reg(ci.b + 1u + ci.c) || r[ci.b].k != RV::Super ||
                    r[ci.b + 1].k != RV::This)
                    return false;
                for (unsigned k = 0; k < ci.c; ++k)
                    if (r[ci.b + 2 + k].k != RV::Const && r[ci.b + 2 + k].k != RV::Arg && r[ci.b + 2 + k].k != RV::Own)
                        return false;
                if (!self(self, r[ci.b].fn, &r[ci.b + 2], ci.c, false))
                    return false;
                r[ci.a] = RV{};
                r[ci.a].k = RV::This;
                break;
            }
            case Op::CheckDerivedRet:
                // `this`, or undefined once `super()` was called.
                if (!reg(ci.a) || !reg(ci.b) ||
                    (r[ci.a].k != RV::This && !(r[ci.a].k == RV::Const && r[ci.a].c.isUndefined() &&
                                                r[ci.b].k == RV::Const && r[ci.b].c == JSValue::boolean(true))))
                    return false;
                break;
            case Op::Ret:
                // Undefined (a derived class's tested above), or `this`.
                if (!reg(ci.a) || (r[ci.a].k != RV::This && (r[ci.a].k != RV::Const || !r[ci.a].c.isUndefined())))
                    return false;
                if (derived && (j == 0 || B->code[j - 1].opcode() != Op::CheckDerivedRet || B->code[j - 1].a != ci.a))
                    return false;
                return true;
            default:
                return false;
            }
        }
        return false;
    };
    std::vector<RV> argv(in.c);
    for (unsigned k = 0; k < in.c; ++k) {
        argv[k].k = RV::Arg;
        argv[k].arg = int(k);
    }
    JSFunction* body = f;
    if (C->flags & CodeBlock::kImplicit) {
        // A class without a constructor of its own (`class I extends B {}`) and without fields: `new` runs the parent's
        // (`constructorToRun`), fixed by the class's shape, on the object made for the class. A parent written out.
        if (f->rare() && isFunction(f->rare()->fieldInit))
            return false;
        JSObject* up = f->proto(vm_);
        if (!up || up->cls() != ObjClass::Function)
            return false;
        body = static_cast<JSFunction*>(up);
        const CodeBlock* U = body->code;
        if ((body->flags & JSFunction::kNative) || otherRealm(vm_, body) || !U || !U->constructor ||
            (U->flags & (CodeBlock::kLazy | CodeBlock::kGenerator | CodeBlock::kAsync | CodeBlock::kAsyncGen |
                         CodeBlock::kImplicit | CodeBlock::kNeedsArgs | CodeBlock::kArgCount | CodeBlock::kRestRegs)))
            return false;
    }
    if (!walk(walk, body, argv.data(), in.c, body == f))
        return false;
    if (out)
        *out = std::move(p);
    return true;
}

/// `new` made in place (`ssaNewPlan`): every check before the object is made. When the heap's current block has no
/// room or a collection is due, the same object is made by the runtime (`scriptVmSsaNewObject`), then filled here.
/// The objects `new` makes in place that are never made (`virt_`): every slot stored is no cell (an argument or a
/// constant), and in the block of the `new`, while a register holds the object, it is read only by reads of what it
/// stored (`ssaLoadElim`), by the test of a method read off it of the shape it has, as the `this` of a callee test and
/// by copies, among instructions done here that make nothing and call nothing; it is dead before the block ends. True
/// when there is one.
bool Baseline::ssaPlanVirtual(const ssa::Graph& g, const std::vector<std::vector<ssa::Bits>>& liveAfter)
{
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    if (std::getenv("SSA_NOVIRT"))
        return false;
    const bool dbg = std::getenv("SSA_VIRTDBG") != nullptr;
#else
    constexpr bool dbg = false;
#endif
    if (ssaOn_ < 2)
        return false;
    const std::uint32_t nb = std::uint32_t(g.blocks.size());
    // (A test decided when the code is made makes no code, whatever it reads: `ssaDecide`.)
    auto decided = [&](std::uint32_t j) { return opt::isConditionalJump(code_->code[j].opcode()) && ssaWay_[g.blockOf[j]] >= 0; };
    auto quietOp = [&](std::uint32_t j) {
        if (decided(j))
            return true;
        switch (code_->code[j].opcode()) {
        case Op::Nop: case Op::Mov: case Op::LoadK: case Op::LoadInt: case Op::LoadUndef: case Op::LoadNull: case Op::LoadTrue:
        case Op::LoadFalse: case Op::LoadHole: case Op::LoadUninit: case Op::JNotCode: case Op::Jmp:
        case Op::Add: case Op::Sub: case Op::Mul: case Op::AddI: case Op::SubI: case Op::MulI: case Op::Inc: case Op::Dec:
        case Op::BitAnd: case Op::BitOr: case Op::BitXor: case Op::BitAndI: case Op::BitOrI: case Op::BitXorI:
        case Op::Shl: case Op::Shr: case Op::UShr: case Op::ShlI: case Op::ShrI: case Op::UShrI: case Op::Neg:
        case Op::Lt: case Op::Le: case Op::Gt: case Op::Ge: case Op::StrictEq: case Op::StrictNe: case Op::Not:
            return native_[j] != 0;
        case Op::CheckObject:
            return native_[j] != 0;
        case Op::GetProp:
            return native_[j] && !ssaColdRead(j);
        default:
            return false;
        }
    };
    bool any = false;
    for (std::uint32_t b = 1; b < nb; ++b) {
        const ssa::Block& bl = g.blocks[b];
        if (!bl.reached)
            continue;
        std::vector<std::uint32_t> at;
        for (std::uint32_t i = bl.start; i < bl.end; i = opt::nextOf(*code_, i))
            at.push_back(i);
        for (std::size_t k = 0; k < at.size(); ++k) {
            const std::uint32_t i = at[k];
            const Ins& in = code_->code[i];
            const std::uint32_t d = g.defBase[i];
            if (in.opcode() != Op::New && in.opcode() != Op::NewObject)
                continue;
            if (dbg) std::fprintf(stderr, "virt cand @%u native %d d %u\n", i, native_[i], d);
            if ((!native_[i] && in.opcode() != Op::NewObject) || d == ssa::kNone || sval_[d].isConst)
                continue;
            SsaNew np;
            VirtObject vo{i, 0, 0, {}};
            bool ok = true;
            std::size_t from = k;  // the last instruction of the making: from here on the object is what it is
            if (in.opcode() == Op::New) {
                if (!ssaNewPlan(i, &np) || !np.selfBoxes.empty() || !np.keyBoxes.empty()) {
                    if (dbg) std::fprintf(stderr, "virt @%u: plan\n", i);
                    continue;
                }
                vo.shape = np.shape;
                vo.aux = np.aux;
                for (const SsaNew::Store& st : np.stores) {
                    if (st.arg >= 0) {
                        const std::uint32_t x = ssaValueBefore(i, in.b + 2u + unsigned(st.arg));
                        ok = ok && x != ssa::kNone && !mayBeCell(x);
                        vo.fields.push_back({st.index, x, 0});
                    } else if (st.arg == -1 && !st.c.isCell()) {
                        vo.fields.push_back({st.index, ssa::kNone, st.c.bits});
                    } else {
                        ok = false;
                    }
                }
            } else {
                // A literal ({x: i, y: 2}): the object, then its properties added in place, with nothing between that may
                // leave the code (an exit makes the object of one shape: the last).
                if (in.b > 16)
                    continue;
                vo.aux = std::uint8_t(in.b);
                vo.shape = vm_.rootShapeFor(vm_.protos.object, vo.aux)->id;
                for (std::size_t kk = k + 1; kk < at.size(); ++kk) {
                    const std::uint32_t j = at[kk];
                    const Ins& ij = code_->code[j];
                    const Op op = ij.opcode();
                    if (op == Op::Mov || op == Op::LoadInt || op == Op::LoadUndef || op == Op::LoadNull || op == Op::LoadTrue ||
                        op == Op::LoadFalse || op == Op::Nop || (op == Op::LoadK && sval_[g.defBase[j]].isConst)) {
                        if (ij.a == in.a)
                            break;  // (the object's register written: what follows does not see it there)
                        if (op == Op::Mov && ij.b == in.a)
                            break;  // (copied: the escape scan below follows the copy)
                        continue;
                    }
                    if (op != Op::InitProp || ij.a != in.a || !native_[j] || !ssaAddFast(j))
                        break;
                    const InlineCache& ic = code_->caches[code_->code[j + 1].a];
                    const std::uint32_t x = ssaValueBefore(j, ij.c);
                    if (ic.shape != vo.shape || ic.index >= vo.aux || x == ssa::kNone || mayBeCell(x)) {
                        ok = false;
                        break;
                    }
                    bool had = false;
                    for (VirtField& f : vo.fields)
                        if (f.index == ic.index) {
                            f = {ic.index, x, 0};
                            had = true;
                        }
                    if (!had)
                        vo.fields.push_back({ic.index, x, 0});
                    vo.shape = ic.next;
                    from = kk;
                }
                if (!ok) {
                    if (dbg) std::fprintf(stderr, "virt @%u: literal ok %d props %zu\n", i, ok, from - k);
                    continue;
                }
                np.shape = vo.shape;
            }
            // While a register holds it.
            std::vector<unsigned> holds{in.a};
            auto held = [&](unsigned r) { return std::find(holds.begin(), holds.end(), r) != holds.end(); };
            // In its block and on into the one block after it, when that block has no other way in (a method inlined after a guard).
            std::uint32_t cb = b;
            std::vector<std::uint32_t> cat = at;
            auto alive = [&](std::size_t kk) {
                for (unsigned r : holds)
                    if (ssa::bitTest(liveAfter[cb][kk], r))
                        return true;
                return false;
            };
            bool dead = alive(from) == false;
            for (std::size_t kk = from + 1; ok && !dead; ++kk) {
                if (kk == cat.size()) {
                    std::uint32_t next = ssa::kNone;
                    unsigned nsucc = 0;
                    for (std::uint32_t sb : g.blocks[cb].succs)
                        if (g.blocks[sb].reached) {
                            next = sb;
                            ++nsucc;
                        }
                    unsigned npred = 0;
                    if (nsucc == 1)
                        for (std::uint32_t pb : g.blocks[next].preds)
                            npred += g.blocks[pb].reached ? 1u : 0u;
                    if (nsucc != 1 || npred != 1 || g.blocks[next].loopHeader)
                        break;
                    cb = next;
                    cat.clear();
                    for (std::uint32_t x = g.blocks[cb].start; x < g.blocks[cb].end; x = opt::nextOf(*code_, x))
                        cat.push_back(x);
                    kk = 0;
                    if (cat.empty())
                        break;
                }
                const std::uint32_t j = cat[kk];
                const Ins& ij = code_->code[j];
                const Op op = ij.opcode();
                if (!quietOp(j)) {
                    if (dbg) std::fprintf(stderr, "virt @%u: not quiet @%u %s native %d\n", i, j, opName(op), native_[j]);
                    ok = false;
                    break;
                }
                const opt::Effects& e = ssa_->eff[j];
                bool reads = false;
                for (std::uint16_t r : e.rd)
                    reads = reads || held(r);
                if (reads) {
                    if (op == Op::Mov || op == Op::CheckObject || decided(j)) {
                    } else if (op == Op::GetProp && elim_[j]) {
                    } else if (op == Op::GetProp && g.defBase[j] != ssa::kNone && sval_[g.defBase[j]].isConst) {
                        bool shapeOk = false;
                        for (const ReadEntry& re : ssaReadEntries(j))
                            shapeOk = shapeOk || re.shape == np.shape;
                        ok = shapeOk;
                    } else if (op == Op::JNotCode && !held(ij.a) && (held(unsigned(ij.a) + 1u) || ssa::guardExits(*code_, j))) {
                        // (The test reads the callee; the way out of the code makes the object for the call.)
                    } else {
                        ok = false;
                    }
                    if (!ok && dbg) std::fprintf(stderr, "virt @%u: read by @%u %s elim %d\n", i, j, opName(op), elim_[j]);
                }
                if (!ok)
                    break;
                const bool copy = op == Op::Mov && held(ij.b);
                for (std::uint16_t r : e.wr)
                    holds.erase(std::remove(holds.begin(), holds.end(), unsigned(r)), holds.end());
                if (copy)
                    holds.push_back(ij.a);
                dead = !alive(kk);
            }
            if (!ok || !dead) {
                if (dbg) std::fprintf(stderr, "virt @%u: ok %d dead %d end %u\n", i, ok, dead, bl.end);
                continue;
            }
            if (virt_.empty()) {
                virt_.assign(g.values.size(), 0);
                virtOf_.assign(g.values.size(), 0);
            }
            virt_[d] = 1;
            virtOf_[d] = std::uint32_t(virtObjs_.size());
            virtObjs_.push_back(std::move(vo));
            any = true;
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
            if (dbg)
                std::fprintf(stderr, "virtual %s @%u v%u\n", in.opcode() == Op::New ? "new" : "literal", i, d);
#endif
        }
    }
    return any;
}

/// The functions this code makes that are never made (`virt_`), with the boxes of their variables: a `Closure` whose
/// variables are all boxes made just before it in its block (`NewBox`, of what is no cell), and from the first of those
/// boxes on, while a register holds the function or a box, they are read only by copies, by the test of the callee of a
/// call run in place (of that code: nothing to test), and by reads of a variable through the function that are no reads
/// by now (`ssaLoadElim`: the box that took, what it was made with), among instructions done here that make nothing and
/// call nothing; no box is written; all are dead before the block (or the one way on from it) ends. An exit that finds
/// one alive makes it (`scriptVmSsaExit`). True when there is one.
bool Baseline::ssaPlanVirtualClosures(const ssa::Graph& g, const std::vector<std::vector<ssa::Bits>>& liveAfter)
{
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    if (std::getenv("SSA_NOVIRT") || std::getenv("SSA_NOVIRTFN"))
        return false;
    const bool dbg = std::getenv("SSA_VIRTDBG") != nullptr;
#else
    constexpr bool dbg = false;
#endif
    if (ssaOn_ < 2)
        return false;
    const std::uint32_t nb = std::uint32_t(g.blocks.size());
    auto quietOp = [&](std::uint32_t j) {
        switch (code_->code[j].opcode()) {
        case Op::Nop: case Op::Mov: case Op::LoadK: case Op::LoadInt: case Op::LoadUndef: case Op::LoadNull: case Op::LoadTrue:
        case Op::LoadFalse: case Op::LoadHole: case Op::LoadUninit: case Op::JNotCode: case Op::Jmp:
        case Op::Add: case Op::Sub: case Op::Mul: case Op::AddI: case Op::SubI: case Op::MulI: case Op::Inc: case Op::Dec:
        case Op::BitAnd: case Op::BitOr: case Op::BitXor: case Op::BitAndI: case Op::BitOrI: case Op::BitXorI:
        case Op::Shl: case Op::Shr: case Op::UShr: case Op::ShlI: case Op::ShrI: case Op::UShrI: case Op::Neg:
        case Op::Lt: case Op::Le: case Op::Gt: case Op::Ge: case Op::StrictEq: case Op::StrictNe: case Op::Not:
            return native_[j] != 0;
        case Op::GetBox: case Op::FnBox:
            return elim_[j] != 0;
        default:
            return false;
        }
    };
    bool any = false;
    for (std::uint32_t b = 1; b < nb; ++b) {
        const ssa::Block& bl = g.blocks[b];
        if (!bl.reached)
            continue;
        std::vector<std::uint32_t> at;
        for (std::uint32_t i = bl.start; i < bl.end; i = opt::nextOf(*code_, i))
            at.push_back(i);
        for (std::size_t k = 0; k < at.size(); ++k) {
            const std::uint32_t i = at[k];
            const Ins& in = code_->code[i];
            const std::uint32_t d = g.defBase[i];
            if (in.opcode() != Op::Closure || elim_[i] || d == ssa::kNone || sval_[d].isConst || in.b >= code_->children.size() ||
                (d < virt_.size() && virt_[d]))
                continue;
            CodeBlock* child = code_->children[in.b];
            const std::size_t n = child->upvals.size();
            // (A function of a kind with a prototype of its own, or the first of its code, is the runtime's to make.)
            if (n == 0 || n > 6 || child->made < 2 || JSFunction::bytesFor(std::uint32_t(n)) > 128 ||
                (child->flags & (CodeBlock::kGenerator | CodeBlock::kAsync | CodeBlock::kAsyncGen | CodeBlock::kSmall | CodeBlock::kLazy)))
                continue;
            // Its boxes: each made in this block before it, of what is no cell.
            VirtObject fo{i, 0, 0, {}};
            fo.kind = 2;
            fo.child = child;
            std::vector<VirtObject> boxes;
            std::vector<std::size_t> boxAt;  // (where in `at`)
            bool ok = true;
            std::size_t firstAt = k;
            for (std::size_t u = 0; u < n && ok; ++u) {
                const UpvalDesc& ud = child->upvals[u];
                const std::uint32_t vb = ud.fromParentLocal ? ssaValueBefore(i, ud.index + closureBase(in)) : ssa::kNone;
                ok = vb != ssa::kNone && !sval_[vb].isConst && g.values[vb].kind == ssa::Value::Def &&
                     !(vb < virt_.size() && virt_[vb]);
                if (!ok)
                    break;
                const std::uint32_t pb = g.values[vb].at;
                const auto where = std::find(at.begin(), at.begin() + std::ptrdiff_t(k), pb);
                ok = where != at.begin() + std::ptrdiff_t(k) && code_->code[pb].opcode() == Op::NewBox && g.defBase[pb] == vb &&
                     std::find(fo.boxes.begin(), fo.boxes.end(), vb) == fo.boxes.end();
                if (!ok)
                    break;
                const std::uint32_t x = ssaValueBefore(pb, code_->code[pb].a);
                ok = x != ssa::kNone && !mayBeCell(x) && !(x < virt_.size() && virt_[x]);
                if (!ok)
                    break;
                fo.boxes.push_back(vb);
                fo.fields.push_back({std::uint32_t(u), x, 0});
                VirtObject bo{pb, 0, 0, {{0, x, 0}}};
                bo.kind = 1;
                boxes.push_back(std::move(bo));
                boxAt.push_back(std::size_t(where - at.begin()));
                firstAt = std::min(firstAt, boxAt.back());
            }
            if (!ok) {
                if (dbg) std::fprintf(stderr, "virt fn @%u: boxes\n", i);
                continue;
            }
            // While a register holds one: 0 the function, 1 + u the box of its variable u.
            std::vector<std::pair<unsigned, unsigned>> holds;
            auto heldAs = [&](unsigned r) {
                for (const auto& h : holds)
                    if (h.first == r)
                        return int(h.second);
                return -1;
            };
            std::uint32_t cb = b;
            std::vector<std::uint32_t> cat = at;
            auto alive = [&](std::size_t kk) {
                for (const auto& h : holds)
                    if (ssa::bitTest(liveAfter[cb][kk], h.first))
                        return true;
                return false;
            };
            bool dead = false;
            for (std::size_t kk = firstAt; ok && !dead; ++kk) {
                if (kk == cat.size()) {
                    std::uint32_t next = ssa::kNone;
                    unsigned nsucc = 0;
                    for (std::uint32_t sb : g.blocks[cb].succs)
                        if (g.blocks[sb].reached) {
                            next = sb;
                            ++nsucc;
                        }
                    unsigned npred = 0;
                    if (nsucc == 1)
                        for (std::uint32_t pb : g.blocks[next].preds)
                            npred += g.blocks[pb].reached ? 1u : 0u;
                    if (nsucc != 1 || npred != 1 || g.blocks[next].loopHeader || next <= cb)
                        break;
                    cb = next;
                    cat.clear();
                    for (std::uint32_t x = g.blocks[cb].start; x < g.blocks[cb].end; x = opt::nextOf(*code_, x))
                        cat.push_back(x);
                    kk = 0;
                    if (cat.empty())
                        break;
                }
                const std::uint32_t j = cat[kk];
                const Ins& ij = code_->code[j];
                const Op op = ij.opcode();
                const opt::Effects& e = ssa_->eff[j];
                // One of its own boxes, or the function itself: made here.
                int makes = -1;
                if (cb == b && j == i)
                    makes = 0;
                for (std::size_t u = 0; u < boxes.size() && cb == b; ++u)
                    if (boxes[u].at == j)
                        makes = int(1 + u);
                if (makes < 0 && !quietOp(j)) {
                    if (dbg) std::fprintf(stderr, "virt fn @%u: not quiet @%u %s native %d\n", i, j, opName(op), native_[j]);
                    ok = false;
                    break;
                }
                int gives = -1;  // what the register written holds after it
                if (makes > 0) {
                    ok = heldAs(ij.a) < 0;  // (a box of a box is no value)
                    gives = makes;
                } else if (makes == 0) {
                    // (Its variables' registers hold its boxes: `fo.boxes` are the values there.)
                    for (std::uint16_t r : e.rd)
                        if (const int h = heldAs(r); h == 0)
                            ok = false;
                    gives = 0;
                } else {
                    bool reads = false;
                    for (std::uint16_t r : e.rd)
                        reads = reads || heldAs(r) >= 0;
                    if (op == Op::Mov) {
                        gives = heldAs(ij.b);
                    } else if (op == Op::FnBox) {
                        // (No read by now: the box that took.)
                        const int h = heldAs(ij.b);
                        ok = h <= 0;
                        if (h == 0) {
                            ok = ij.c < fo.boxes.size() && g.defBase[j] == fo.boxes[ij.c];
                            gives = int(1 + ij.c);
                        }
                    } else if (op == Op::GetBox) {
                        // (No read by now: what the box was made with.)
                        const int h = heldAs(ij.b);
                        ok = h != 0 && (h < 0 || g.defBase[j] == boxes[std::size_t(h - 1)].fields[0].value);
                    } else if (op == Op::JNotCode && heldAs(ij.a) == 0 && heldAs(unsigned(ij.a) + 1u) < 0) {
                        // The callee of a call run in place: of that code, as `ssaBranch` finds (no test made).
                        const JSValue want = code_->consts[ij.b];
                        ok = want.isInt32() && vm_.codeByUid(std::uint64_t(want.asInt32())) == child &&
                             ssaValueBefore(j, ij.a) == d;
                    } else if (reads) {
                        ok = false;
                    }
                    if (!ok && dbg) std::fprintf(stderr, "virt fn @%u: read by @%u %s elim %d\n", i, j, opName(op), elim_[j]);
                }
                if (!ok)
                    break;
                for (std::uint16_t r : e.wr)
                    holds.erase(std::remove_if(holds.begin(), holds.end(), [&](const auto& h) { return h.first == unsigned(r); }),
                                holds.end());
                if (gives >= 0)
                    holds.emplace_back(unsigned(ij.a), unsigned(gives));
                // (Before the function is made its boxes may rest in no register for a moment: not dead yet.)
                dead = !(cb == b && kk < k) && !alive(kk);
            }
            if (!ok || !dead) {
                if (dbg) std::fprintf(stderr, "virt fn @%u: ok %d dead %d\n", i, ok, dead);
                continue;
            }
            if (virt_.empty()) {
                virt_.assign(g.values.size(), 0);
                virtOf_.assign(g.values.size(), 0);
            }
            for (std::size_t u = 0; u < boxes.size(); ++u) {
                virt_[fo.boxes[u]] = 1;
                virtOf_[fo.boxes[u]] = std::uint32_t(virtObjs_.size());
                virtObjs_.push_back(std::move(boxes[u]));
            }
            virt_[d] = 1;
            virtOf_[d] = std::uint32_t(virtObjs_.size());
            virtObjs_.push_back(std::move(fo));
            any = true;
            if (dbg) std::fprintf(stderr, "virtual function @%u v%u\n", i, d);
        }
    }
    return any;
}

std::uint32_t Baseline::ssaPromCandidate(const ssa::Graph& g, std::uint32_t h)
{
    const ssa::Block& hb = g.blocks[h];
    if (ssaOn_ < 2 || !hb.reached || !hb.loopHeader || hb.noEntry ||
        (hb.start < code_->prof.size() && (code_->prof[hb.start] & opt::kProfFailed)))
        return ssa::kNone;
    for (std::uint32_t b = h + 1; b < g.blocks.size() && g.blocks[b].start < hb.loopEnd; ++b)
        if (g.blocks[b].reached && g.blocks[b].loopHeader)
            return ssa::kNone;  // (innermost loops only)
    std::uint32_t box = ssa::kNone;
    bool reads = false;
    for (std::uint32_t i = hb.start; i < hb.loopEnd; i = opt::nextOf(*code_, i)) {
        if (i < g.blockOf.size() && g.blockOf[i] != ssa::kNone && !g.blocks[g.blockOf[i]].reached)
            continue;
        const Ins& in = code_->code[i];
        const Op op = in.opcode();
        if (op == Op::PutUpval || op == Op::Call || op == Op::New)
            return ssa::kNone;
        if (op == Op::PutBox) {
            const std::uint32_t b = ssaValueBefore(i, in.a);
            if (b == ssa::kNone || (box != ssa::kNone && box != b))
                return ssa::kNone;
            box = b;
        }
    }
    if (box == ssa::kNone || sval_[box].isConst)
        return ssa::kNone;
    for (std::uint32_t i = hb.start; i < hb.loopEnd && !reads; i = opt::nextOf(*code_, i))
        reads = code_->code[i].opcode() == Op::GetBox && ssaValueBefore(i, code_->code[i].b) == box;
    // Made before the loop.
    const ssa::Value& bv = g.values[box];
    const std::uint32_t at = bv.kind == ssa::Value::Def ? bv.at : bv.kind == ssa::Value::Phi ? g.blocks[bv.at].start : 0;
    if (!reads || (bv.kind != ssa::Value::Entry && at >= hb.start && at < hb.loopEnd))
        return ssa::kNone;
    return box;
}

/// `kPromX` = what `promBox_` holds, as a double; to `bad` when it is watched (a write moves the epoch) or holds no number
/// (rax, rcx, rdx lost).
void Baseline::ssaPromBoxLoad(Label& bad)
{
    loadValue(promBox_, RAX);
    a_.testI8(mem(RAX, kHdrAux), Box::kWatched);
    a_.jcc(CNE, bad);
    a_.mov(RCX, mem(RAX, kBoxValue));
    unboxDouble(kPromX, RCX, RDX, &bad);
}

void Baseline::ssaMakeVirtual(std::uint32_t from, std::uint32_t v, unsigned r)
{
    const VirtObject& vo = virtObjs_[virtOf_[v]];
    const std::uint32_t last = ssa_->blocks[from].last;
    // The slot of `r` lets go of what it held, and the runtime may collect: every live value gets an owner first.
    {
        std::vector<std::uint8_t> clobber(code_->nregs, 0);
        clobber[r] = 1;
        ssa::Bits keep = ssa_->blocks[from].liveOut;
        ssa::bitClear(keep, r);
        ssaSync({}, keep, clobber);
        if (ssaFailed_)
            return;
    }
    exitAt_ = -1;
    Label& failed = ssaExit(last);  // (the jump runs again in the baseline code, which makes it)
    exitAt_ = -1;
    Label slowAlloc, allocated, after;
    allocObject(vo.shape, vo.aux, slowAlloc);
    a_.bind(allocated);
    for (const VirtField& f : vo.fields) {
        const Mem slot = mem(RAX, kObjInline + std::int32_t(8 * f.index));
        if (f.value == ssa::kNone) {
            const std::int64_t bits = std::int64_t(f.bits);
            if (bits >= INT32_MIN && bits <= INT32_MAX) {
                a_.mov(slot, std::int32_t(bits));
            } else {
                a_.movImm(RCX, f.bits);
                a_.mov(slot, RCX);
            }
            continue;
        }
        loadValue(f.value, RCX);
        a_.mov(slot, RCX);
    }
    if (def_) {
        a_.mov(R(r), RAX);
    } else {
        a_.mov(RDI, R(r));
        a_.mov(R(r), RAX);
        release(RDI);
    }
    a_.jmp(after);
    a_.bind(slowAlloc);
    {
        const std::vector<int> keep = ssaLiveRegs();
        ssaSaveRegs(keep);
        a_.mov(RDI, R12);
        a_.movImm(RSI, vo.shape);
        a_.movImm(RDX, vo.aux);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmSsaNewObject));
        a_.callC(RAX);
        ssaRestoreRegs(keep);
        a_.test(RAX, RAX);
        a_.jcc(CE, failed);
        a_.jmp(allocated);
    }
    a_.bind(after);
    frame_[r] = v;
}

bool Baseline::ssaPlanLoopVirtual(ssa::Graph& g)
{
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    if (std::getenv("SSA_NOVIRT") || std::getenv("SSA_NOLOOPVIRT"))
        return false;
    const bool dbg = std::getenv("SSA_VIRTDBG") != nullptr;
#else
    constexpr bool dbg = false;
#endif
    if (ssaOn_ < 2)
        return false;
    const std::uint32_t nb = std::uint32_t(g.blocks.size());
    auto inLoop = [&](const ssa::Block& hb, std::uint32_t i) { return i >= hb.start && i < hb.loopEnd; };
    // What an in-place `new` stores, by slot: a value (no cell) or a constant (no cell). False when it is not one.
    struct Fields
    {
        std::uint32_t shape = 0, aux = 0;
        std::vector<VirtField> f;  // by slot, sorted
    };
    auto fieldsOf = [&](std::uint32_t v, Fields& out) {
        const ssa::Value& sv = g.values[v];
        if (sv.kind != ssa::Value::Def || sval_[v].isConst || code_->code[sv.at].opcode() != Op::New || !native_[sv.at] ||
            (v < virt_.size() && virt_[v]) || g.defBase[sv.at] != v)
            return false;
        SsaNew np;
        if (!ssaNewPlan(sv.at, &np) || !np.selfBoxes.empty() || !np.keyBoxes.empty())
            return false;
        out.shape = np.shape;
        out.aux = np.aux;
        out.f.clear();
        const unsigned base = code_->code[sv.at].b + 2u;
        for (const SsaNew::Store& st : np.stores) {
            if (st.arg >= 0) {
                const std::uint32_t x = ssaValueBefore(sv.at, base + unsigned(st.arg));
                if (x == ssa::kNone || mayBeCell(x))
                    return false;
                out.f.push_back({st.index, x, 0});
            } else if (st.arg == -1 && !st.c.isCell()) {
                out.f.push_back({st.index, ssa::kNone, st.c.bits});
            } else {
                return false;
            }
        }
        std::sort(out.f.begin(), out.f.end(), [](const VirtField& a, const VirtField& b) { return a.index < b.index; });
        for (std::size_t k = 1; k < out.f.size(); ++k)
            if (out.f[k].index == out.f[k - 1].index)
                return false;
        return true;
    };
    struct Cand
    {
        std::uint32_t h, p, f, n;
        std::size_t fwd, back;
        Fields ff, nf;
    };
    std::vector<Cand> cands;
    for (std::uint32_t h = 1; h < nb; ++h) {
        const ssa::Block& hb = g.blocks[h];
        if (!hb.reached || !hb.loopHeader || hb.preds.size() != 2 ||
            (hb.start < code_->prof.size() && (code_->prof[hb.start] & opt::kProfFailed)))
            continue;
        const std::size_t fwd = hb.preds[0] < h ? 0 : 1, back = 1 - fwd;
        if (hb.preds[fwd] >= h || hb.preds[back] < h)
            continue;
        for (std::uint32_t p : hb.phis) {
            const ssa::Value& pv = g.values[p];
            if (pv.in.size() != 2)
                continue;
            Cand c{h, p, pv.in[fwd], pv.in[back], fwd, back, {}, {}};
            if (!fieldsOf(c.n, c.nf) || !inLoop(hb, g.values[c.n].at) || !fieldsOf(c.f, c.ff) || inLoop(hb, g.values[c.f].at) ||
                c.ff.shape != c.nf.shape || c.ff.aux != c.nf.aux || c.ff.f.size() != c.nf.f.size())
                continue;
            bool same = true;
            for (std::size_t k = 0; k < c.ff.f.size() && same; ++k) {
                const VirtField &a = c.ff.f[k], &b = c.nf.f[k];
                same = a.index == b.index && (a.value == ssa::kNone) == (b.value == ssa::kNone) && (a.value != ssa::kNone || a.bits == b.bits);
            }
            if (same)
                cands.push_back(std::move(c));
        }
    }
    if (cands.empty())
        return false;
    // Who reads each of them, and how: one pass with the names the code has.
    struct Read
    {
        std::uint32_t at;
        std::uint32_t v;
    };
    std::vector<Read> reads;
    std::vector<std::uint8_t> watched(g.values.size(), 0);
    for (const Cand& c : cands)
        watched[c.p] = watched[c.f] = watched[c.n] = 1;
    for (std::uint32_t b = 1; b < nb; ++b) {
        const ssa::Block& bl = g.blocks[b];
        if (!bl.reached)
            continue;
        std::vector<std::uint32_t> names = bl.nameIn;
        for (std::uint32_t i = bl.start; i < bl.end; i = opt::nextOf(*code_, i)) {
            const Ins& in = code_->code[i];
            const opt::Effects& e = ssa_->eff[i];
            for (std::uint16_t r : e.rd)
                if (r < names.size() && names[r] != ssa::kNone && watched[names[r]])
                    reads.push_back({i, names[r]});
            for (std::uint16_t r : g.held(i))
                if (r < names.size() && names[r] != ssa::kNone && watched[names[r]])
                    reads.push_back({i, names[r] | 0x80000000u});  // (held across: as good as read)
            if (in.opcode() == Op::Mov) {
                names[in.a] = names[in.b];
                continue;
            }
            for (std::size_t w = 0; w < e.wr.size(); ++w)
                names[e.wr[w]] = g.defBase[i] + std::uint32_t(w);
        }
    }
    bool any = false;
    std::vector<std::uint32_t> alias(g.values.size());
    for (std::uint32_t v = 0; v < alias.size(); ++v)
        alias[v] = v;
    std::vector<std::uint32_t> taken;  // values already used by a candidate
    for (Cand& c : cands) {
        const ssa::Block& hb = g.blocks[c.h];
        if (std::find(taken.begin(), taken.end(), c.f) != taken.end() || std::find(taken.begin(), taken.end(), c.n) != taken.end())
            continue;
        const std::uint32_t shape = c.nf.shape;
        // The reads: of the phi and of the new, in the loop only, each a copy, a field read (to its value), a method read
        // that is a constant, or the callee test that takes it as `this`; of the object from before, copies only.
        std::vector<std::pair<std::uint32_t, std::uint32_t>> fieldReads;  // (instruction, slot) of the phi
        bool ok = true;
        for (const Read& rd : reads) {
            const std::uint32_t v = rd.v & 0x7FFFFFFFu;
            if (v != c.p && v != c.n && v != c.f)
                continue;
            if (rd.v & 0x80000000u) {
                ok = false;
                break;
            }
            const std::uint32_t j = rd.at;
            const Ins& ij = code_->code[j];
            const Op op = ij.opcode();
            if (op == Op::Mov)
                continue;
            if (v == c.f || !inLoop(hb, j)) {
                ok = false;
                break;
            }
            if (op == Op::GetProp && elim_[j])
                continue;
            if (op == Op::GetProp && native_[j] && g.defBase[j] != ssa::kNone && sval_[g.defBase[j]].isConst) {
                bool shapeOk = false;
                for (const ReadEntry& re : ssaReadEntries(j))
                    shapeOk = shapeOk || re.shape == shape;
                if (shapeOk)
                    continue;
            }
            if (op == Op::JNotCode && native_[j] && ssaValueBefore(j, ij.a) != v && ssaValueBefore(j, unsigned(ij.a) + 1u) == v)
                continue;
            if (op == Op::GetProp && native_[j] && v == c.p && g.defBase[j] != ssa::kNone) {
                const std::vector<ReadEntry> es = ssaReadEntries(j);
                if (es.size() == 1 && !es[0].holder && !es[0].absent && !es[0].view && es[0].shape == shape) {
                    bool has = false;
                    for (const VirtField& f : c.ff.f)
                        has = has || (f.index == es[0].index && f.value != ssa::kNone);
                    if (has) {
                        fieldReads.emplace_back(j, es[0].index);
                        continue;
                    }
                }
            }
            if (dbg)
                std::fprintf(stderr, "loopvirt phi v%u: read of v%u by @%u %s\n", c.p, v, j, opName(op));
            ok = false;
            break;
        }
        // Where they live: the phi only in the loop; the new in the loop, and out of it only into phis of blocks after it.
        for (std::uint32_t b = 1; b < nb && ok; ++b) {
            const ssa::Block& bl = g.blocks[b];
            if (!bl.reached)
                continue;
            const bool inside = bl.start >= hb.start && bl.start < hb.loopEnd;
            for (unsigned r = 0; r < bl.nameIn.size() && ok; ++r) {
                if (!ssa::bitTest(bl.liveIn, r))
                    continue;
                const std::uint32_t v = bl.nameIn[r];
                if ((v == c.p || v == c.n) && !inside)
                    ok = false;
            }
            for (std::uint32_t q : bl.phis) {
                if (q == c.p)
                    continue;
                for (std::uint32_t x : g.values[q].in)
                    if (x == c.p || (x == c.n && inside))
                        ok = false;
            }
        }
        if (!ok) {
            if (dbg)
                std::fprintf(stderr, "loopvirt phi v%u: refused\n", c.p);
            continue;
        }
        // The fields' phis.
        VirtObject po{g.values[c.n].at, shape, c.nf.aux, {}};
        std::vector<std::uint32_t> feeds;
        for (std::size_t k = 0; k < c.ff.f.size(); ++k) {
            const VirtField &a = c.ff.f[k], &b = c.nf.f[k];
            if (a.value == ssa::kNone) {
                po.fields.push_back(a);
                continue;
            }
            ssa::Value pv;
            pv.kind = ssa::Value::Phi;
            pv.reg = g.values[c.p].reg;
            pv.at = c.h;
            pv.in.assign(2, ssa::kNone);
            pv.in[c.fwd] = a.value;
            pv.in[c.back] = b.value;
            g.values.push_back(std::move(pv));
            const std::uint32_t id = std::uint32_t(g.values.size() - 1);
            g.blocks[c.h].phis.push_back(id);
            alias.push_back(id);
            po.fields.push_back({a.index, id, 0});
            feeds.push_back(a.value);
        }
        for (const auto& [j, slot] : fieldReads)
            for (const VirtField& f : po.fields)
                if (f.index == slot) {
                    alias[g.defBase[j]] = f.value;
                    g.defBase[j] = f.value;
                    elim_[j] = 1;
                }
        virt_.resize(g.values.size(), 0);
        virtOf_.resize(g.values.size(), 0);
        virtFeeds_.resize(g.values.size());
        virt_[c.p] = 1;
        virtOf_[c.p] = std::uint32_t(virtObjs_.size());
        virtObjs_.push_back(std::move(po));
        virt_[c.n] = 1;
        virtOf_[c.n] = std::uint32_t(virtObjs_.size());
        virtObjs_.push_back(VirtObject{g.values[c.n].at, shape, c.nf.aux, c.nf.f});
        virtFeeds_[c.f] = std::move(feeds);
        taken.push_back(c.f);
        taken.push_back(c.n);
        any = true;
        if (dbg)
            std::fprintf(stderr, "loop virtual phi v%u (new @%u v%u, from v%u)\n", c.p, g.values[c.n].at, c.n, c.f);
    }
    if (!any)
        return false;
    auto real = [&](std::uint32_t v) {
        while (v != ssa::kNone && v < alias.size() && alias[v] != v)
            v = alias[v];
        return v;
    };
    for (ssa::Block& bl : g.blocks) {
        for (std::uint32_t& v : bl.nameIn)
            v = real(v);
        for (std::uint32_t& v : bl.nameOut)
            v = real(v);
    }
    for (ssa::Value& sv : g.values)
        for (std::uint32_t& v : sv.in)
            v = real(v);
    // (A second read of a field, `o.x + o.x`, has the name of the first by now, `ssaLoadElim`.)
    for (std::uint32_t& v : g.defBase)
        v = real(v);
    // (And what such an object holds: a field that a round only passes on was read from the object before, `new K(o.x)`.)
    for (VirtObject& o : virtObjs_)
        for (VirtField& f : o.fields)
            f.value = real(f.value);
    for (std::vector<std::uint32_t>& feeds : virtFeeds_)
        for (std::uint32_t& v : feeds)
            v = real(v);
    return true;
}

/// The tests of a `new` made in place (`ssaNewPlan` gave `p`), of constructor value `vf`: the constructor, its shape, its prototype, the validity
/// of what its body was read with; to `bad` if one fails.
void Baseline::ssaNewGuards(std::uint32_t vf, SsaNew& p, Label& bad)
{
    holdValue(p.fn);
    holdValue(p.proto);
    const SVal& callee = sval_[vf];
    if (callee.isConst && callee.bits == p.fn.bits) {
        a_.movImm(RAX, p.fn.bits);  // (the function itself: nothing to compare)
    } else {
        loadValue(vf, RAX);
        a_.movImm(RCX, p.fn.bits);
        a_.cmp(RCX, RAX);
        a_.jcc(CNE, bad);
    }
    a_.cmpI32(mem(RAX, 0), std::int32_t(p.fnShape));
    a_.jcc(CNE, bad);
    a_.mov(RDX, mem(RAX, kObjSlots));
    a_.movImm(RCX, p.proto.bits);
    a_.cmp(RCX, mem(RDX, 16));
    a_.jcc(CNE, bad);
    std::sort(p.cells.begin(), p.cells.end());
    p.cells.erase(std::unique(p.cells.begin(), p.cells.end()), p.cells.end());
    for (ValidityCell* c : p.cells) {
        hold(c);
        a_.movImm(RCX, reinterpret_cast<std::uint64_t>(c));
        a_.cmpI32(mem(RCX, kValidityValid), 0);
        a_.jcc(CE, bad);
    }
    for (const Box* box : p.selfBoxes) {
        a_.movImm(RDX, reinterpret_cast<std::uint64_t>(box));
        a_.movImm(RCX, p.fn.bits);
        a_.cmp(RCX, mem(RDX, kBoxValue));
        a_.jcc(CNE, bad);
    }
    for (const auto& [box, bits] : p.keyBoxes) {
        holdValue(JSValue::raw(bits));
        a_.movImm(RDX, reinterpret_cast<std::uint64_t>(box));
        a_.movImm(RCX, bits);
        a_.cmp(RCX, mem(RDX, kBoxValue));
        a_.jcc(CNE, bad);
    }
}

bool Baseline::ssaNew(std::uint32_t i, const ssa::Bits& liveAfter)
{
    SsaNew p;
    if (!ssaNewPlan(i, &p))
        return false;
    const Ins& in = code_->code[i];
    if (!(i < newKnown_.size() && newKnown_[i]))
        ssaNewGuards(name_[in.b], p, ssaExit(i));
    if (const std::uint32_t d = ssa_->defBase[i]; d < virt_.size() && virt_[d]) {
        // Never made (`ssaPlanVirtual`): what reads it reads what it stored; an exit makes it.
        name_[in.a] = d;
        vDef_[d] = vKnown_[d] = kVObj;
        ssaKnow(d, kVObj, p.shape);
        return true;
    }
    // The result's register lets go of what it held, and the runtime may collect: every live value, and every argument
    // stored, gets an owner first.
    {
        std::vector<std::uint8_t> clobber(code_->nregs, 0);
        clobber[in.a] = 1;
        ssa::Bits keep = liveAfter;
        ssa::bitClear(keep, in.a);
        std::vector<unsigned> args;
        for (const SsaNew::Store& st : p.stores)
            if (st.arg >= 0 && mayBeCell(name_[in.b + 2u + unsigned(st.arg)]))  // (a number needs no owner)
                args.push_back(in.b + 2u + unsigned(st.arg));
        ssaSync(args, keep, clobber);
        if (ssaFailed_)
            return true;
    }
    exitAt_ = -1;
    Label& failed = ssaExit(i);  // the runtime could not make it: the instruction runs again in the interpreter
    exitAt_ = -1;
    Label slowAlloc, allocated, after;
    allocObject(p.shape, p.aux, slowAlloc);
    a_.bind(allocated);
    for (const SsaNew::Store& st : p.stores) {
        const Mem slot = mem(RAX, kObjInline + std::int32_t(8 * st.index));
        if (st.own) {
            // The constructor's own slot: inline in it, or in its slot array (its shape is checked: the place holds).
            auto* fn = static_cast<JSFunction*>(asObject(p.fn));
            JSValue* inl = fn->inl();
            if (st.own >= inl && st.own < inl + fn->h.aux) {
                a_.movImm(RDX, reinterpret_cast<std::uint64_t>(st.own));
                a_.mov(RCX, mem(RDX, 0));
            } else {
                a_.movImm(RDX, reinterpret_cast<std::uint64_t>(&fn->slots));
                a_.mov(RDX, mem(RDX, 0));
                a_.mov(RCX, mem(RDX, std::int32_t(8 * (st.own - fn->slots))));
            }
            a_.mov(slot, RCX);
            continue;
        }
        if (st.arg < 0) {
            const std::int64_t bits = std::int64_t(st.c.bits);
            if (st.c.isCell()) {
                // A function a private method names: held by the code, counted for the object.
                holdValue(st.c);
                a_.movImm(RCX, st.c.bits);
                a_.mov(slot, RCX);
            } else if (bits >= INT32_MIN && bits <= INT32_MAX) {
                a_.mov(slot, std::int32_t(bits));
            } else {
                a_.movImm(RCX, st.c.bits);
                a_.mov(slot, RCX);
            }
            continue;
        }
        const std::uint32_t v = name_[in.b + 2u + unsigned(st.arg)];
        loadValue(v, RCX);
        a_.mov(slot, RCX);
    }
    // Into the result's slot, which owns it (a deferred one holds it without a count, as the table does).
    if (def_) {
        a_.mov(R(in.a), RAX);
    } else {
        a_.mov(RDI, R(in.a));
        a_.mov(R(in.a), RAX);
        release(RDI);
    }
    a_.mov(RAX, R(in.a));
    a_.jmp(after);
    a_.bind(slowAlloc);
    {
        const std::vector<int> keep = ssaLiveRegs();
        ssaSaveRegs(keep);
        a_.mov(RDI, R12);
        a_.movImm(RSI, p.shape);
        a_.movImm(RDX, p.aux);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmSsaNewObject));
        a_.callC(RAX);
        ssaRestoreRegs(keep);
        a_.test(RAX, RAX);
        a_.jcc(CE, failed);
        a_.jmp(allocated);
    }
    a_.bind(after);
    ssaDef(i, kVObj);
    frame_[in.a] = ssa_->defBase[i];
    ssaKnow(ssa_->defBase[i], kVObj, p.shape);
    return true;
}

/// `new Array()` or `new Array(n)` of the language's own `Array`, or `new Map()` (or `Set`, `WeakMap`, `WeakSet`) with no
/// argument, `new Date()` or `new Date(v)`, or `new Uint8Array(n)` and the other kinds: the constructor it was.
JSValue Baseline::ssaNewArrayPlan(std::uint32_t i)
{
    const Ins& in = code_->code[i];
    if (ssaOn_ < 2 || in.opcode() != Op::New || in.c > 1 || (i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed)))
        return JSValue::undefined();
    const JSValue f = guessBefore(i, in.b);
    if (f.bits == vm_.arrayConstructor.bits)
        return f;
    if (!isFunction(f))
        return JSValue::undefined();
    auto* const fn = static_cast<JSFunction*>(asObject(f));
    if (!(fn->flags & JSFunction::kNative) || otherRealm(vm_, fn) || !fn->rare()->boundTarget.isUndefined())
        return JSValue::undefined();
    if ((in.c == 0 && fn->rare()->native == tableCtorNative() && vm_.prototypeAt2(fn)) || fn->rare()->native == dateCtorNative() ||
        (in.c == 1 && (fn->flags & JSFunction::kTypedCtor)))
        return f;
    return JSValue::undefined();
}

/// `new` of `ssaNewArrayPlan`, for an array `n` an int32 that makes a dense array: the object made by the runtime without
/// the call sequence. Anything else leaves.
void Baseline::ssaNewArray(std::uint32_t i, const ssa::Bits& liveAfter)
{
    const Ins& in = code_->code[i];
    const JSValue f = ssaNewArrayPlan(i);
    const bool table = f.bits != vm_.arrayConstructor.bits;
    // (A Date or a typed array: made by `scriptVmSsaNewNative`, which looks at the argument itself.)
    const bool native = table && static_cast<JSFunction*>(asObject(f))->rare()->native != tableCtorNative();
    if (table)
        holdValue(f);
    Label& bad = ssaExit(i);
    loadValue(name_[in.b], RAX);
    a_.movImm(RCX, f.bits);
    a_.cmp(RAX, RCX);
    a_.jcc(CNE, bad);
    if (in.c == 1 && !native) {
        loadI32(name_[in.b + 2u], RDX, &bad);
        a_.aluI32(7, RDX, std::int32_t(JSArray::kMaxDenseGap));
        a_.jcc(CA, bad);  // also a negative one
    }
    // The result's register lets go of what it held, and the runtime may collect: every live value gets an owner first.
    {
        std::vector<std::uint8_t> clobber(code_->nregs, 0);
        clobber[in.a] = 1;
        ssa::Bits keep = liveAfter;
        ssa::bitClear(keep, in.a);
        ssaSync({}, keep, clobber);
        if (ssaFailed_)
            return;
    }
    exitAt_ = -1;
    Label& failed = ssaExit(i);  // the runtime could not make it: the instruction runs again in the interpreter
    exitAt_ = -1;
    // A few elements: the array made here, its holes in its own cell (`JSArray::small`); else the runtime's way.
    Label made, viaRuntime;
    bool inPlace = false;
    // Of the kind that arrays made at this place turned into (`VM::newFreshArray`), else of int32s.
    const std::uint16_t turned = i < code_->elemProf.size() ? code_->elemProf[i] : 0;
    const ObjClass born = !vm_.arrayKinds || (turned & elemprof::kArray) ? ObjClass::Array
                          : turned & elemprof::kNumArray ? ObjClass::NumArray : ObjClass::IntArray;
    const bool values = born == ObjClass::Array;
    if (!table) {
        if (in.c == 1) {
            loadI32(name_[in.b + 2u], RSI, &failed);  // (checked above: never taken)
            a_.aluI32(7, RSI, std::int32_t(JSArray::kSmall));
            a_.jcc(CA, viaRuntime);
        }
        inPlace = allocArray(viaRuntime, born, values ? 0 : vm_.arraySiteOf(code_, i));
        if (inPlace) {
            a_.movImm(RCX, born == ObjClass::NumArray ? JSArray::kNumHole : kHole);
            for (std::uint32_t k = 0; k < JSArray::kSmall; ++k)
                a_.mov(mem(RAX, std::int32_t(offsetof(JSArray, small) + 8 * k)), RCX);
            if (in.c == 1) {
                loadI32(name_[in.b + 2u], RSI, &failed);
                a_.mov32(mem(RAX, kArrayLength), RSI);
            }
            a_.jmp(made);
        }
        a_.bind(viaRuntime);
    }
    const std::vector<int> keepRegs = ssaLiveRegs();
    if (native) {
        if (in.c == 1)
            loadValue(name_[in.b + 2u], RDX);
        else
            a_.movImm(RDX, kUndefined);
        a_.movImm(RCX, in.c);
    }
    if (table)
        a_.movImm(RSI, f.bits);
    else if (in.c == 1)
        loadI32(name_[in.b + 2u], RSI, &failed);  // (checked above: never taken)
    else
        a_.movImm(RSI, 0);
    ssaSaveRegs(keepRegs);
    if (!table) {
        a_.mov32(RSI, RSI);
        a_.movImm(RDX, reinterpret_cast<std::uint64_t>(code_));
        a_.movImm(RCX, i);
    }
    a_.mov(RDI, R12);
    a_.movImm(RAX, reinterpret_cast<std::uint64_t>(native ? reinterpret_cast<void*>(&scriptVmSsaNewNative) : table ? reinterpret_cast<void*>(&scriptVmSsaNewTable) : reinterpret_cast<void*>(&scriptVmSsaNewArray)));
    a_.callC(RAX);
    ssaRestoreRegs(keepRegs);
    a_.test(RAX, RAX);
    a_.jcc(CE, failed);
    a_.bind(made);
    // Into the result's slot, which owns it (a deferred one holds it without a count).
    if (def_) {
        a_.mov(R(in.a), RAX);
    } else {
        a_.mov(RDI, R(in.a));
        a_.mov(R(in.a), RAX);
        release(RDI);
    }
    a_.mov(RAX, R(in.a));
    // That it is an array of values is known here, but is no fact of the value's definition (`vDef_`): the kind an
    // array is made of follows what its place has learned (`VM::newFreshArray`), so an array made at this place by
    // older code or by the baseline code, which comes in at a loop's head, may be of int32s or of doubles. The way in
    // checks what is known, not what definitions say.
    ssaDef(i, kVObj);
    if (!table && values)
        ssaKnow(ssa_->defBase[i], kVArray);
    frame_[in.a] = ssa_->defBase[i];
}

bool Baseline::ssaPrivateSite(std::uint32_t i) const
{
    const PrivateCache* const found = code_->privCacheAt(i);
    return code_->code[i].opcode() == Op::GetElem && (code_->flags & CodeBlock::kPrivate) && found && found->key && found->shape;
}

/// The strings the VM keeps for each character below 256, all made now (by the compiler, which may make cells), so that
/// compiled code that hands them out never makes one.
void Baseline::ssaSmallStrings()
{
    for (unsigned c = 0; c < 256; ++c)
        if (vm_.smallStrings[c].isUndefined()) {
            const char16_t unit = char16_t(c);
            vm::release(makeString(vm_, StringView(&unit, 1)));  // (the cache keeps its own count)
        }
}

/// An element read that has only met strings (`s[i]`): a character of a string, done here (`ssaStringRead`).
bool Baseline::ssaStringSite(std::uint32_t i) const
{
    return ssaOn_ >= 2 && code_->code[i].opcode() == Op::GetElem && i < code_->elemProf.size() &&
           code_->elemProf[i] == elemprof::kString && !(i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed)) &&
           !ssaPrivateSite(i);
}

/// `s[i]` of `ssaStringSite`: a string and an int32 index within it, the character below 256 read from its units (or its
/// bytes) and given as the string the VM keeps for it (one made the first time). A rope is joined first. Anything else
/// leaves.
void Baseline::ssaStringRead(std::uint32_t i)
{
    const Ins& in = code_->code[i];
    Label& bad = ssaExit(i);
    const std::uint32_t vs = name_[in.b];
    loadValue(vs, RSI);
    needStringV(vs, RSI, bad);
    loadI32(name_[in.c], RDX, &bad);
    a_.mov32(RDX, RDX);
    Label again, inl, wide, narrow, rope, have, made;
    a_.bind(again);
    a_.alu32(7, RDX, mem(RSI, kStrLength));
    a_.jcc(CAE, bad);  // also a negative index
    a_.testI8(mem(RSI, kStrBits), StringCell::kOutOfLine);
    a_.jcc(CE, inl);
    a_.testI8(mem(RSI, kStrBits), StringCell::kRope);
    a_.jcc(CNE, rope);
    a_.mov(RCX, mem(RSI, kStrChars));
    a_.testI8(mem(RSI, kStrBits), StringCell::kLatin1);
    a_.jcc(CE, wide);
    a_.movzx8(RCX, mem(RCX, RDX, 1));
    a_.jmp(have);
    a_.bind(inl);
    a_.lea(RCX, mem(RSI, kStrChars));
    a_.bind(wide);
    a_.movzx16(RCX, mem(RCX, RDX, 2));
    a_.aluI32(7, RCX, 255);
    a_.jcc(CA, bad);
    a_.bind(have);
    ssaSmallStrings();
    a_.movImm(RDX, reinterpret_cast<std::uint64_t>(&vm_.smallStrings[0]));
    a_.mov(RAX, mem(RDX, RCX, 8));
    a_.cmpI(RAX, std::int32_t(kUndefined));
    a_.jcc(CNE, made);
    a_.jmp(bad);  // (none while the VM is not being torn down: see `ssaSmallStrings`)
    a_.bind(rope);
    {
        const std::vector<int> keep = ssaLiveRegs();
        ssaSaveRegs(keep);
        a_.mov(RDI, RSI);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmSsaFlatten));
        a_.callC(RAX);
        ssaRestoreRegs(keep);
        loadValue(vs, RSI);
        loadI32(name_[in.c], RDX, &bad);
        a_.mov32(RDX, RDX);
        a_.jmp(again);
    }
    a_.bind(made);
    // (Kept for the VM's life: borrowed as a read of a property is.)
    ssaDef(i, 0);
}

void Baseline::ssaPrivateRead(std::uint32_t i)
{
    const Ins& in = code_->code[i];
    const PrivateCache& pc = *code_->privCacheAt(i);
    const JSValue key = JSValue::cell(reinterpret_cast<CellPtr>(const_cast<void*>(pc.key)));
    holdValue(key);
    Label& bad = ssaExit(i);
    const std::uint32_t kv = name_[in.c];
    if (!sval_[kv].isConst || sval_[kv].bits != key.bits) {
        loadValue(kv, RCX);
        a_.movImm(RDX, key.bits);
        a_.cmp(RCX, RDX);
        a_.jcc(CNE, bad);
    }
    const std::uint32_t v = name_[in.b];
    const Reg o = valueReg(v), d = defReg(i);
    needCellV(v, o, bad);
    if (vShape_[v] != pc.shape) {
        a_.cmpI32(mem(o, 0), std::int32_t(pc.shape));
        a_.jcc(CNE, bad);
    }
    a_.mov(d, slotMem(pc.shape, pc.index, o));
    ssaKnow(v, kVObj, pc.shape);
    ssaDefIn(i, d, 0);
}

bool Baseline::ssaAddFast(std::uint32_t i) const
{
    const Op op = code_->code[i].opcode();
    if (ssaOn_ < 2 || (op != Op::PutProp && op != Op::InitProp) || i + 1 >= n_ || code_->code[i + 1].opcode() != Op::Cache)
        return false;
    const std::uint16_t cacheId = code_->code[i + 1].a;
    if (cacheId == kNoCache || (i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed)))
        return false;
    const InlineCache& ic = code_->caches[cacheId];
    return ic.shape != 0 && ic.next != 0 && !ic.holder && !ic.pad && ic.index < 200 &&
           (op == Op::InitProp || !ic.validity || ic.validity->valid);
}

void Baseline::ssaPutAdd(std::uint32_t i)
{
    const Ins& in = code_->code[i];
    const InlineCache& ic = code_->caches[code_->code[i + 1].a];
    const std::uint32_t v = name_[in.a], x = name_[in.c];
    Label& bad = ssaExit(i);
    loadValue(v, RAX);
    needCellV(v, RAX, bad);
    if (vShape_[v] != ic.shape) {
        a_.cmpI32(mem(RAX, 0), std::int32_t(ic.shape));
        a_.jcc(CNE, bad);
    }
    if (in.opcode() == Op::PutProp) {
        // An add: no setter on the way (the cell), an object that may grow.
        if (ic.validity) {
            hold(ic.validity);
            a_.movImm(RCX, reinterpret_cast<std::uint64_t>(ic.validity));
            a_.cmpI32(mem(RCX, kValidityValid), 0);
            a_.jcc(CE, bad);
        }
        a_.testI8(mem(RAX, kHdrFlags), std::uint8_t(cellflags::kIsProto | cellflags::kNotExtensible));
        a_.jcc(CNE, bad);
    } else if (definesField(*code_, i)) {
        a_.testI8(mem(RAX, kHdrFlags), std::uint8_t(cellflags::kNotExtensible));
        a_.jcc(CNE, bad);
    }
    addSlot(ic.shape, ic.index, bad);
    loadValue(x, RCX);
    a_.mov(mem(RDX, 0), RCX);
    a_.mov32(mem(RAX, 0), std::int32_t(ic.next));
    // (Another value of the shape it had may be the same object.)
    for (const std::uint32_t other : touched_)
        if (vShape_[other] == ic.shape)
            vShape_[other] = 0;
    ssaKnow(v, kVObj, ic.next);
}

JSFunction* Baseline::ssaMathCallee(std::uint32_t i, std::uint32_t callee)
{
    const Ins& in = code_->code[i];
    if (ssaOn_ < 2 || in.opcode() != Op::Call || in.c < 1 || in.c > kMostMinMax ||
        (i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed)))
        return nullptr;
    auto take = [&](JSValue v) -> JSFunction* {
        if (!isFunction(v))
            return nullptr;
        auto* f = static_cast<JSFunction*>(asObject(v));
        if (!(f->flags & JSFunction::kNative) || otherRealm(vm_, f) || !f->rare())
            return nullptr;
        const MathOp m = mathOp(f->rare()->native, f->rare()->nativeData);
        // One argument, two for Math.imul, two and more for Math.min and Math.max (each one more is one more step).
        const bool minMax = m == MathOp::Min || m == MathOp::Max;
        if (m == MathOp::None || (minMax ? in.c < 2u : in.c != (m == MathOp::Imul ? 2u : 1u)) ||
            (m >= MathOp::Min && !(Asm::fpMath() && (Asm::hasToInt32() || Asm::kShortInt32))))
            return nullptr;
        return f;
    };
    if (callee != ssa::kNone && sval_[callee].isConst)
        return take(JSValue::raw(sval_[callee].bits));
    if (i == toldAt_)
        return take(guessBefore(i, in.b));
    // The instruction that wrote the callee's register last: a read of a property of a global object, through copies (a
    // guess: the call compares the callee).
    std::uint16_t reg = in.b;
    int copies = 0;
    for (std::uint32_t j = i; (j = writerBefore(j, reg)) != ~0u;) {
        const Ins& r = code_->code[j];
        if (r.opcode() == Op::Mov && r.a == reg && r.b != reg && ++copies <= 4) {
            reg = r.b;
            continue;
        }
        if (r.opcode() != Op::GetProp || r.a != reg)
            return nullptr;
        const JSValue base = guessBefore(j, r.b);
        if (!isObject(base))
            return nullptr;
        std::uint8_t attrs = 0;
        JSValue* slot = asObject(base)->findOwn(vm_, code_->atoms[r.c], &attrs);
        return slot && !(attrs & attr::kAccessor) ? take(*slot) : nullptr;
    }
    return nullptr;
}

/// `power` of two numbers into xmm0 (anything else leaves): a square and a square root here, the rest by the C function.
void Baseline::ssaPower(std::uint32_t va, std::uint32_t vb, Label& bad)
{
    const JSValue k = vb != ssa::kNone && sval_[vb].isConst ? JSValue::raw(sval_[vb].bits) : JSValue::undefined();
    Label done;
    loadF64(va, 0, &bad);
    if (k.isNumber() && k.asNumber() == 2) {
        a_.mulsd(0, 0);
        return;
    }
    if (k.isNumber() && k.asNumber() == 0.5) {
        // (Of x + 0: -0 gives 0. Not a number: the root of what is below zero, minus infinity among it.)
        a_.movImm(RDX, 0);
        a_.movqToX(1, RDX);
        a_.addsd(1, 0);
        a_.sqrtsd(1, 1);
        Label call;
        a_.ucomisd(1, 1);
        a_.jcc(CP, call);
        a_.movaps(0, 1);
        a_.jmp(done);
        a_.bind(call);
    }
    loadF64(vb, 1, &bad);
    const std::vector<int> keep = ssaLiveRegs();
    ssaSaveRegs(keep);
    a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmJitPower));
    a_.callC(RAX);
    ssaRestoreRegs(keep);
    a_.bind(done);
}

/// The call of `mathOf_`: the callee checked to be that function, the arguments numbers.
void Baseline::ssaMathCall(std::uint32_t i, JSFunction* f)
{
    const Ins& in = code_->code[i];
    holdValue(toJSValue(f));
    Label& bad = ssaExit(i);
    const std::uint32_t vf = name_[in.b], va = name_[in.b + 2u], def = ssa_->defBase[i];
    if (!(sval_[vf].isConst && sval_[vf].bits == toJSValue(f).bits) && !(vf < hoistedIs_.size() && hoistedIs_[vf] == toJSValue(f).bits)) {
        loadValue(vf, RAX);
        a_.movImm(RCX, toJSValue(f).bits);
        a_.cmp(RAX, RCX);
        a_.jcc(CNE, bad);
    }
    auto defInt = [&]() {
        if (sval_[def].rep == kRepI32) {
            ssaDefI32(i);
        } else if (sval_[def].rep == kRepF64) {
            const int x = defF64Reg(i);
            a_.cvtsi2sd32(x, RAX);
            ssaDefF64(i, x, true);
        } else {
            a_.mov32(RAX, RAX);
            a_.or_(RAX, R14);
            ssaDef(i, kVInt | kVNotCell);
        }
    };
    auto defDouble = [&](bool tame = false) {  // in xmm0
        if (sval_[def].rep == kRepF64) {
            ssaDefF64(i, 0, tame);
        } else if (sval_[def].rep == kRepI32) {
            exactInt32(RAX, 0, bad);
            ssaDefI32(i);
        } else {
            boxNumber0();
            ssaDef(i, kVNotCell);
        }
    };
    const MathOp m = mathOp(f->rare()->native, f->rare()->nativeData);
    if (m == MathOp::Imul) {
        loadToInt32(va, RAX, bad);
        loadToInt32(name_[in.b + 3u], RCX, bad);
        a_.imul32(RAX, RCX);
        defInt();
        return;
    }
    if (m == MathOp::Clz32) {
        loadToInt32(va, RAX, bad);
        a_.clz32(RAX);
        defInt();
        return;
    }
    if (m == MathOp::Min || m == MathOp::Max) {
        // The first argument, then each of the others against what is in hand.
        bool ints = true;
        for (std::uint32_t k = 0; k < in.c; ++k)
            ints = ints && known(name_[in.b + 2u + k], kVInt);
        if (ints) {
            loadI32(va, RAX, nullptr);
            for (std::uint32_t k = 1; k < in.c; ++k) {
                Label first;
                loadI32(name_[in.b + 2u + k], RCX, nullptr);
                a_.alu32(7, RAX, RCX);
                a_.jcc(m == MathOp::Min ? CLE : CGE, first);
                a_.mov32(RAX, RCX);
                a_.bind(first);
            }
            defInt();
            return;
        }
        // Every argument is checked to be a number before the result is anything: an exit runs the call again.
        loadF64(va, 0, &bad);
        for (std::uint32_t k = 1; k < in.c; ++k) {
            loadF64(name_[in.b + 2u + k], 1, &bad);
            if (m == MathOp::Min)
                a_.minsd(0, 1);
            else
                a_.maxsd(0, 1);
        }
        defDouble();
        return;
    }
    if (known(va, kVInt) && (m == MathOp::Floor || m == MathOp::Ceil || m == MathOp::Trunc || m == MathOp::Round || m == MathOp::Abs)) {
        loadI32(va, RAX, nullptr);
        if (m == MathOp::Abs) {
            Label ok;
            a_.test32(RAX, RAX);
            a_.jcc(CNS, ok);
            a_.aluI32(7, RAX, INT32_MIN);
            a_.jcc(CE, bad);
            a_.neg32(RAX);
            a_.bind(ok);
        }
        defInt();
        return;
    }
    if (m == MathOp::Sqrt || m == MathOp::Fround || (Asm::fpMath() && m != MathOp::Unary)) {
        const int x = !sval_[va].isConst && sval_[va].rep == kRepF64 && sval_[va].reg >= 0 ? sval_[va].reg : 1;
        if (x == 1)
            loadF64(va, 1, &bad);
        switch (m) {
        case MathOp::Floor: a_.floorsd(0, x); break;
        case MathOp::Ceil: a_.ceilsd(0, x); break;
        case MathOp::Trunc: a_.truncsd(0, x); break;
        case MathOp::Round: a_.roundsd(0, x); break;
        case MathOp::Abs: a_.abssd(0, x); break;
        case MathOp::Sqrt:
            if (hasAvx() && sval_[def].rep == kRepF64 && sval_[def].reg >= 0) {
                // Into the result's own register, the argument as the merged operand (no wait on what the register held).
                a_.vsd(0x51, sval_[def].reg, x, x);
                ssaDefF64(i, sval_[def].reg, tameIn(va));
                return;
            }
            a_.sqrtsd(0, x);
            break;
        default: a_.cvtsd2ss(0, x); a_.cvtss2sd(0, 0); break;
        }
        // (Each hands a NaN on as it came, the sign aside, or makes the processor's own.)
        defDouble(tameIn(va));
        return;
    }
    // The C function of its data, the live registers saved.
    loadF64(va, 0, &bad);
    const std::vector<int> keep = ssaLiveRegs();
    ssaSaveRegs(keep);
    a_.movImm(RAX, reinterpret_cast<std::uint64_t>(f->rare()->nativeData));
    a_.callC(RAX);
    ssaRestoreRegs(keep);
    defDouble();
}

/// A leaf native (`JSFunction::kLeaf`) the callee of call `i` is: a constant, a data property of the object a global
/// names (`Number.isInteger`), or a method a read found on a prototype (`o.hasOwnProperty`).
JSFunction* Baseline::ssaLeafCallee(std::uint32_t i, std::uint32_t callee)
{
    const Ins& in = code_->code[i];
#if defined(_WIN32)
    return nullptr;  // (the call below passes its arguments in the System V registers)
#endif
    if (ssaOn_ < 2 || in.opcode() != Op::Call || in.c > Context::NumberEntry::kMost || (i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed)))
        return nullptr;
    auto take = [&](JSValue v) -> JSFunction* {
        if (!isFunction(v))
            return nullptr;
        auto* f = static_cast<JSFunction*>(asObject(v));
        if (const Context::NumberEntry* entry = host::numberEntry(f))
            return entry->count == in.c && !otherRealm(vm_, f) ? f : nullptr;
        if (in.c > kMostLeafArgs)
            return nullptr;
        return (f->flags & JSFunction::kNative) && f->rare() && f->rare()->boundTarget.isUndefined() &&
                       ((f->flags & JSFunction::kLeaf) || (in.c && f->rare()->native == arrayIsArrayNative()) ||
                        (in.c == 2 && (f->rare()->native == mathPowNative() || f->rare()->native == mathAtan2Native() ||
                                       f->rare()->native == mathHypotNative())) ||
                        (in.c == 1 && f->rare()->native == stringFromCharCodeNative()) ||
                        ((in.c == 1 || in.c == 2) && f->rare()->native == parseIntNative()) ||
                        ((in.c == 2 || in.c == 3) && f->rare()->native == reflectOpNative() && !f->rare()->nativeData) ||
                        (in.c == 2 && f->rare()->native == reflectOpNative() && f->rare()->nativeData == reinterpret_cast<void*>(2)) ||
                        (in.c == 1 && f->rare()->native == reflectProtoNative() && !f->rare()->nativeData) ||
                        (in.c == 1 && f->rare()->native == regexpTestNative()) ||
                        (in.c == 1 && f->rare()->native == stringCharNative() && !f->rare()->nativeData) ||
                        (in.c == 0 && (f->rare()->native == dateGetTimeNative() || f->rare()->native == dateGetterNative())) ||
                        ((in.c == 1 || in.c == 2) &&
                         (f->rare()->native == stringIndexOfNative() ||
                          (f->rare()->native == arrayIndexOfNative() && f->rare()->nativeData != reinterpret_cast<void*>(2)))))
                   ? f
                   : nullptr;
    };
    if (callee != ssa::kNone && sval_[callee].isConst)
        return take(JSValue::raw(sval_[callee].bits));
    if (i == toldAt_)
        return take(guessBefore(i, in.b));
    // (Through copies: a guess, the call compares the callee.)
    std::uint16_t reg = in.b;
    // What the frame that waits for this code holds in `reg`, if it is live there (a dead register may hold anything).
    auto inFrame = [&]() -> JSFunction* {
        if (!waiting_.R || !ssa_)
            return nullptr;
        if (waiting_.at == ~0u)
            return reg >= 1 && reg <= std::min<std::uint32_t>(waiting_.args, code_->nparams) ? take(waiting_.R[reg]) : nullptr;
        const std::uint32_t b = waiting_.at < ssa_->blockOf.size() ? ssa_->blockOf[waiting_.at] : ssa::kNone;
        return b != ssa::kNone && ssa::bitTest(ssa_->blocks[b].liveIn, reg) ? take(waiting_.R[reg]) : nullptr;
    };
    JSFunction* held = inFrame();
    int copies = 0;
    for (std::uint32_t j = i; (j = writerBefore(j, reg)) != ~0u;) {
        const Ins& r = code_->code[j];
        if (r.opcode() == Op::Mov && r.a == reg && r.b != reg && ++copies <= 4) {
            reg = r.b;
            held = held ? held : inFrame();
            continue;
        }
        if (r.opcode() != Op::GetProp && r.a == reg)
            if (JSFunction* f = take(guessBefore(i, reg)))  // (a variable that holds the function)
                return f;
        if (r.opcode() != Op::GetProp || r.a != reg)
            return held;
        // A method its cache found on a prototype, the same under each shape; else (an own property, `Number.isInteger`)
        // the base's own data property.
        JSValue fv = JSValue::undefined();
        for (const ReadEntry& re : ssaReadEntries(j)) {
            if (re.absent)
                return nullptr;
            const JSValue v = re.holder ? *re.holder->slotAt(re.index) : JSValue::undefined();
            if (v.isUndefined() || (!fv.isUndefined() && v != fv)) {
                fv = JSValue::undefined();
                break;
            }
            fv = v;
        }
        if (fv.isUndefined()) {
            if (const std::int32_t index = ssaStringProtoIndex(j); index >= 0)
                return take(*ssaPrimitiveProto(j)->slotAt(std::uint32_t(index)));  // (a method of a string)
            const JSValue base = guessBefore(j, r.b);
            if (!isObject(base))
                return held;
            std::uint8_t attrs = 0;
            JSValue* slot = asObject(base)->findOwn(vm_, code_->atoms[r.c], &attrs);
            if (!slot || (attrs & attr::kAccessor))
                return nullptr;
            fv = *slot;
        }
        return take(fv);
    }
    return held;  // (a parameter)
}

/// The call of `leafOf_`: the callee checked to be that function, then the function called here with the arguments
/// boxed on the machine stack and only the live registers kept (a leaf runs no script and makes no cell, so neither the
/// frame nor the stack top is told).
void Baseline::ssaLeafCall(std::uint32_t i, JSFunction* f)
{
    const Ins& in = code_->code[i];
    holdValue(toJSValue(f));
    Label& bad = ssaExit(i);
    const std::uint32_t vf = name_[in.b];
    if (!(sval_[vf].isConst && sval_[vf].bits == toJSValue(f).bits)) {
        loadValue(vf, RAX);
        a_.movImm(RCX, toJSValue(f).bits);
        a_.cmp(RAX, RCX);
        a_.jcc(CNE, bad);
    }
    if (const Context::NumberEntry* entry = host::numberEntry(f))
        return ssaNumberCall(i, *entry, bad);
    const FastNative nat = f->rare()->native;
    const std::uint32_t a0 = in.c > 0 ? name_[in.b + 2u] : ssa::kNone;
    auto answer = [&](bool b) {
        a_.movImm(RAX, JSValue::boolean(b).bits);
        ssaDef(i, kVBool | kVNotCell);
    };
    Label done;
    if (nat == stringFromCharCodeNative()) {
        // `String.fromCharCode(c)` of an int32 whose unit is below 256: the string the VM keeps for it (made by now).
        ssaSmallStrings();
        loadI32(a0, RCX, &bad);
        a_.aluI32(4, RCX, 0xFFFF);
        a_.aluI32(7, RCX, 255);
        a_.jcc(CA, bad);
        a_.movImm(RDX, reinterpret_cast<std::uint64_t>(&vm_.smallStrings[0]));
        a_.mov(RAX, mem(RDX, RCX, 8));
        a_.cmpI(RAX, std::int32_t(kUndefined));
        a_.jcc(CE, bad);
        ssaDef(i, 0);  // (kept for the VM's life: borrowed)
        return;
    }
    if (nat == regexpTestNative()) {
        // `re.test(s)` of a RegExp as a literal made it and a string: the matcher from a direct call, the live registers
        // kept (no script runs, no cell is made). Anything else leaves.
        loadValue(name_[in.b + 1u], RSI);
        needObjV(name_[in.b + 1u], RSI, bad);
        loadValue(a0, RDX);
        needString(RDX, bad);
        const std::vector<int> keep = ssaLiveRegs();
        ssaSaveRegs(keep);
        a_.mov(RDI, R12);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmSsaRegexpTest));
        a_.callC(RAX);
        ssaRestoreRegs(keep);
        a_.test(RAX, RAX);
        a_.jcc(CE, bad);
        ssaDef(i, kVBool | kVNotCell);
        return;
    }
    if (nat == dateGetTimeNative() || nat == dateGetterNative()) {
        loadValue(name_[in.b + 1u], RDI);
        const std::vector<int> keep = ssaLiveRegs();
        ssaSaveRegs(keep);
        a_.movImm(RSI, reinterpret_cast<std::uint64_t>(f->rare()->nativeData));
        a_.movImm(RAX, nat == dateGetterNative() ? reinterpret_cast<std::uint64_t>(&scriptVmSsaDatePart)
                                                 : reinterpret_cast<std::uint64_t>(&scriptVmSsaDateTime));
        a_.callC(RAX);
        ssaRestoreRegs(keep);
        a_.test(RAX, RAX);
        a_.jcc(CE, bad);
        ssaDef(i, kVNotCell);
        return;
    }
    if (nat == reflectOpNative() || nat == reflectProtoNative()) {
        // (A data property is the same whatever the receiver of `Reflect.get(o, k, receiver)` is; anything else leaves.)
        loadValue(a0, RSI);
        if (nat == reflectOpNative())
            loadValue(name_[in.b + 3u], RDX);
        const std::vector<int> keep = ssaLiveRegs();
        ssaSaveRegs(keep);
        a_.mov(RDI, R12);
        a_.movImm(RCX, nat == reflectProtoNative() ? 16 : reinterpret_cast<std::uintptr_t>(f->rare()->nativeData));
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmReflect));
        a_.callC(RAX);
        ssaRestoreRegs(keep);
        a_.test(RAX, RAX);
        a_.jcc(CE, bad);
        ssaDef(i, 0);
        return;
    }
    if (nat == stringCharNative()) {
        ssaSmallStrings();
        loadValue(name_[in.b + 1u], RSI);
        needStringV(name_[in.b + 1u], RSI, bad);
        loadI32(a0, RDX, &bad);
        const std::vector<int> keep = ssaLiveRegs();
        ssaSaveRegs(keep);
        a_.mov(RDI, R12);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmSsaCharAt));
        a_.callC(RAX);
        ssaRestoreRegs(keep);
        a_.test(RAX, RAX);
        a_.jcc(CE, bad);
        ssaDef(i, 0);  // (kept for the VM's life: borrowed)
        return;
    }
    if (nat == stringIndexOfNative() || nat == arrayIndexOfNative()) {
        // `s.includes(k)`, `s.indexOf(k, from)` and their family of strings, `a.includes(v)` and `a.indexOf(v)`: a direct call
        // with the live registers kept. Anything that could run script leaves.
        const auto data = reinterpret_cast<std::uintptr_t>(f->rare()->nativeData);
        loadValue(name_[in.b + 1u], RSI);
        loadValue(a0, RDX);
        if (in.c > 1)
            loadValue(name_[in.b + 3u], RCX);
        else
            a_.movImm(RCX, kUndefined);
        const std::vector<int> keep = ssaLiveRegs();
        ssaSaveRegs(keep);
        a_.mov(RDI, R12);
        a_.movImm(R8, nat == arrayIndexOfNative() ? 16 + data : data);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmSsaSearch));
        a_.callC(RAX);
        ssaRestoreRegs(keep);
        a_.test(RAX, RAX);
        a_.jcc(CE, bad);
        ssaDef(i, kVNotCell);
        return;
    }
    if (nat == parseIntNative()) {
        // `parseInt(s)` or `parseInt(s, radix)` of a string and a radix that is an int32 or absent: what the native finds,
        // a number, from a direct call with the live registers kept (the text is read, nothing else runs; a rope is joined).
        const std::uint32_t a1 = in.c > 1 ? name_[in.b + 3u] : ssa::kNone;
        loadValue(a0, RSI);
        needString(RSI, bad);
        if (a1 == ssa::kNone) {
            a_.movImm(RDX, kUndefined);
        } else {
            loadI32(a1, RDX, &bad);
            a_.mov32(RDX, RDX);
            a_.or_(RDX, R14);
        }
        const std::vector<int> keep = ssaLiveRegs();
        ssaSaveRegs(keep);
        a_.mov(RDI, R12);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmSsaParseInt));
        a_.callC(RAX);
        ssaRestoreRegs(keep);
        a_.test(RAX, RAX);
        a_.jcc(CE, bad);
        ssaDef(i, kVNotCell);
        return;
    }
    if (nat == numberIsNative()) {
        // Number.isInteger (0), isNaN (1), isFinite (2), isSafeInteger (3), of a number in xmm1; anything else is false.
        const int mode = int(reinterpret_cast<std::intptr_t>(f->rare()->nativeData));
        if (a0 == ssa::kNone || known(a0, kVInt))
            return answer(a0 != ssa::kNone && mode != 1);
        Label no, yes;
        loadF64(a0, 1, &no);
        switch (mode) {
        case 1:
            a_.ucomisd(1, 1);
            a_.setccZx(CP, RAX);
            break;
        case 2:
            a_.movaps(0, 1);
            a_.subsd(0, 0);  // 0 when finite, NaN else
            a_.ucomisd(0, 0);
            a_.setccZx(CNP, RAX);
            break;
        default:
            a_.truncsd(0, 1);
            a_.subsd(0, 1);  // +-0 for a finite integer, NaN or not zero else
            a_.movqFromX(RAX, 0);
            a_.add(RAX, RAX);
            a_.jcc(CNE, no);
            if (mode == 3) {
                a_.abssd(0, 1);
                a_.movImm(RCX, 0x433FFFFFFFFFFFFFull);  // 2^53 - 1 as a double
                a_.movqToX(1, RCX);
                a_.ucomisd(1, 0);
                a_.jcc(CB, no);
            }
            a_.jmp(yes);
            break;
        }
        if (mode == 1 || mode == 2) {
            a_.aluI32(1, RAX, std::int32_t(kFalse));
            a_.jmp(done);
        }
        a_.bind(yes);
        a_.movImm(RAX, JSValue::boolean(true).bits);
        a_.jmp(done);
        a_.bind(no);
        a_.movImm(RAX, JSValue::boolean(false).bits);
        a_.bind(done);
        ssaDef(i, kVBool | kVNotCell);
        return;
    }
    if (nat == mathPowNative() || nat == mathAtan2Native() || nat == mathHypotNative()) {
        // Two numbers (anything else leaves: converting it may run script), by the C function of each, with the live
        // registers kept.
        if (nat == mathPowNative()) {
            ssaPower(a0, name_[in.b + 3u], bad);
        } else {
            loadF64(a0, 0, &bad);
            loadF64(name_[in.b + 3u], 1, &bad);
            const std::vector<int> keep = ssaLiveRegs();
            ssaSaveRegs(keep);
            a_.movImm(RAX, nat == mathAtan2Native() ? reinterpret_cast<std::uint64_t>(&mathAtan2Of)
                                                    : reinterpret_cast<std::uint64_t>(&mathHypotOf));
            a_.callC(RAX);
            ssaRestoreRegs(keep);
        }
        const std::uint32_t def = ssa_->defBase[i];
        if (sval_[def].rep == kRepF64) {
            ssaDefF64(i, 0);
        } else if (sval_[def].rep == kRepI32) {
            exactInt32(RAX, 0, bad);
            ssaDefI32(i);
        } else {
            boxNumber0();
            ssaDef(i, kVNotCell);
        }
        return;
    }
    if (nat == arrayIsArrayNative()) {
        // An array of any element kind is one; a proxy, or a function that may be one, leaves (the function there sees
        // through it, or throws); anything else is not.
        if (a0 == ssa::kNone || !mayBeCell(a0))
            return answer(false);
        Label no, plain;
        loadValue(a0, RAX);
        a_.test(RAX, R15);
        a_.jcc(CNE, no);
        a_.cmpI8(mem(RAX, kHdrKind), kObjectKind);
        a_.jcc(CNE, no);
        a_.movzx8(RCX, mem(RAX, kHdrCls));
        a_.aluI32(4, RCX, kClassMask);
        a_.aluI32(7, RCX, std::int32_t(ObjClass::Proxy));
        a_.jcc(CE, bad);
        a_.aluI32(7, RCX, std::int32_t(ObjClass::SparseArray));
        a_.jcc(CE, bad);
        a_.aluI32(7, RCX, std::int32_t(ObjClass::Function));
        a_.jcc(CNE, plain);
        a_.testI8(mem(RAX, kHdrFlags), cellflags::kHasRare);
        a_.jcc(CNE, bad);
        a_.bind(plain);
        a_.aluI32(7, RCX, std::int32_t(ObjClass::Array));
        a_.setccZx(CE, RAX);
        a_.aluI32(1, RAX, std::int32_t(kFalse));
        Label out;
        a_.jmp(out);
        a_.bind(no);
        a_.movImm(RAX, JSValue::boolean(false).bits);
        a_.bind(out);
        ssaDef(i, kVBool | kVNotCell);
        return;
    }
    const bool isSame = nat == objectIsNative() && in.c == 2;
    if (isSame) {
        // Object.is: the same bits are the same value; two int32s are the same only so. Else the function says.
        const std::uint32_t a1 = name_[in.b + 3u];
        if (known(a0, kVInt) && known(a1, kVInt)) {
            loadI32(a0, RAX, nullptr);
            loadI32(a1, RCX, nullptr);
            a_.alu32(7, RAX, RCX);
            a_.setccZx(CE, RAX);
            a_.aluI32(1, RAX, std::int32_t(kFalse));
            ssaDef(i, kVBool | kVNotCell);
            return;
        }
        Label differ;
        loadValue(a0, RAX);
        loadValue(a1, RCX);
        a_.cmp(RAX, RCX);
        a_.jcc(CNE, differ);
        a_.movImm(RAX, JSValue::boolean(true).bits);
        a_.jmp(done);
        a_.bind(differ);
    }
    const std::vector<int> keep = ssaLiveRegs();
    const std::int32_t saved = ssaSaveRegs(keep);
    const std::int32_t room = std::int32_t((8 * in.c + 15) & ~15u);
    if (room)
        a_.aluI(5, RSP, room);
    // (The values in slots are where they were: higher by what rsp moved.)
    moveRoom_ = saved + room;
    for (std::uint32_t k = 0; k < in.c; ++k) {
        const std::uint32_t v = name_[in.b + 2u + k];
        if (v == ssa::kNone)
            a_.movImm(RAX, JSValue::undefined().bits);
        else
            loadValue(v, RAX);
        a_.mov(mem(RSP, std::int32_t(8 * k)), RAX);
    }
    const std::uint32_t self = name_[in.b + 1u];
    if (self == ssa::kNone)
        a_.movImm(RSI, JSValue::undefined().bits);
    else
        loadValue(self, RSI);
    moveRoom_ = 0;
    a_.mov(RDX, RSP);
    a_.mov(RDI, R12);
    a_.movImm(RCX, in.c);
    a_.movImm(R8, reinterpret_cast<std::uint64_t>(f->rare()->nativeData));
    a_.movImm(RAX, reinterpret_cast<std::uint64_t>(f->rare()->native));
    a_.callC(RAX);
    if (room)
        a_.aluI(0, RSP, room);
    ssaRestoreRegs(keep);
    a_.bind(done);
    ssaDef(i, isSame || nat == numberIsNative() ? kVBool | kVNotCell : kVNotCell);
}

/// The call of a function of numbers through its second way in (`Context::NumberEntry`): the arguments go into the VM's slots
/// as their kinds say, with the live registers kept around the call. When it fails, the code leaves for the baseline code,
/// which makes the call again: the function then throws what ended this one.
void Baseline::ssaNumberCall(std::uint32_t i, const Context::NumberEntry& entry, Label& bad)
{
    using Entry = Context::NumberEntry;
    const Ins& in = code_->code[i];
    if (entry.function && entry.busy) {
        a_.movImm(RCX, reinterpret_cast<std::uint64_t>(entry.busy));
        a_.mov32(RCX, mem(RCX, 0));
        a_.test32(RCX, RCX);
        a_.jcc(CNE, bad);
    }
    for (unsigned k = 0; k < entry.count; ++k) {
        const std::uint32_t v = name_[in.b + 2u + k];
        const std::int32_t at = kVmNumberSlots + std::int32_t(8 * k);
        if (v == ssa::kNone) {
            a_.jmp(bad);
        } else if (entry.params[k] == Entry::Int32) {
            loadToInt32(v, RAX, bad);
            if (entry.function)
                a_.movsx32(RAX, RAX);  // (a parameter that C declares wider gets the number too)
            else
                a_.mov32(RAX, RAX);
            a_.mov(mem(R12, at), RAX);
        } else {
            loadF64(v, 0, &bad);
            if (entry.params[k] == Entry::Address) {
                a_.cvttsd2si64(RAX, 0);
                a_.movImm(RCX, std::uint64_t(1) << 63);  // NaN, or past the ends
                a_.cmp(RAX, RCX);
                a_.jcc(CE, bad);
                a_.mov(mem(R12, at), RAX);
            } else if (entry.params[k] == Entry::Float) {
                a_.cvtsd2ss(0, 0);
                a_.movqFromX(RAX, 0);
                a_.mov32(RAX, RAX);
                a_.mov(mem(R12, at), RAX);
            } else {
                a_.movsdStore(mem(R12, at), 0);
            }
        }
    }
    const std::vector<int> keep = ssaLiveRegs();
    ssaSaveRegs(keep);
    if (entry.function) {
        static constexpr Reg kWhole[Entry::kMostWhole] = {RDI, RSI, RDX, RCX, R8, R9};
        unsigned whole = 0, fp = 0;
        for (unsigned k = 0; k < entry.count; ++k) {
            const Mem from = mem(R12, kVmNumberSlots + std::int32_t(8 * k));
            if (entry.params[k] == Entry::Int32 || entry.params[k] == Entry::Address)
                a_.mov(kWhole[whole++], from);
            else
                a_.movsdLoad(int(fp++), from);
        }
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(entry.function));
        a_.callC(RAX);
        if (entry.result == Entry::Bool)
            a_.aluI32(4, RAX, 0xFF);
        if (entry.result == Entry::Float || entry.result == Entry::Double)
            a_.movsdStore(mem(R12, kVmNumberSlots), 0);
        else
            a_.mov(mem(R12, kVmNumberSlots), RAX);
        ssaRestoreRegs(keep);
        if (entry.failed) {
            a_.movImm(RAX, reinterpret_cast<std::uint64_t>(entry.failed));
            a_.mov32(RAX, mem(RAX, 0));
            a_.test32(RAX, RAX);
            a_.jcc(CNE, bad);
        }
    } else {
        a_.movImm(RDI, reinterpret_cast<std::uint64_t>(entry.target));
        a_.lea(RSI, mem(R12, kVmNumberSlots));
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(entry.call));
        a_.callC(RAX);
        ssaRestoreRegs(keep);
        a_.test32(RAX, RAX);
        a_.jcc(CNE, bad);
    }
    if (entry.result == Entry::None) {
        a_.movImm(RAX, kUndefined);
        return ssaDef(i, kVNotCell);
    }
    if (entry.result == Entry::Bool) {
        a_.mov32(RAX, mem(R12, kVmNumberSlots));
        if (entry.function) {  // (any bit of the byte says true)
            a_.movImm(RCX, JSValue::boolean(false).bits);
            a_.movImm(RDX, JSValue::boolean(true).bits);
            a_.test32(RAX, RAX);
            a_.cmov(CNE, RCX, RDX);
            a_.mov(RAX, RCX);
            return ssaDef(i, kVBool | kVNotCell);
        }
        a_.aluI32(1, RAX, std::int32_t(kFalse));
        return ssaDef(i, kVBool | kVNotCell);
    }
    const SVal& def = sval_[ssa_->defBase[i]];
    if (entry.result == Entry::Int32) {
        a_.mov32(RAX, mem(R12, kVmNumberSlots));
        if (def.rep == kRepI32)
            return ssaDefI32(i);
        a_.or_(RAX, R14);
        return ssaDef(i, kVInt | kVNotCell);
    }
    a_.movsdLoad(0, mem(R12, kVmNumberSlots));
    if (entry.result == Entry::Float)
        a_.cvtss2sd(0, 0);
    if (def.rep == kRepF64)
        return ssaDefF64(i, 0);
    boxNumber0();
    ssaDef(i, kVNotCell);
}

JSFunction* Baseline::ssaViewCallee(std::uint32_t i)
{
    const Ins& in = code_->code[i];
    if (ssaOn_ < 2 || in.opcode() != Op::Call || in.c < 1 || in.c > 3 || !Asm::fpMath() ||
        (i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed)))
        return nullptr;
    const bool told = i == toldAt_;
    for (std::uint32_t j = i; told || (j = writerBefore(j, in.b)) != ~0u;) {
        const Ins& r = code_->code[j];
        if (!told && (r.opcode() != Op::GetProp || r.a != in.b))
            return nullptr;
        // The method the read found on a prototype (its cache), or on the prototype of a DataView it ran on.
        JSValue fv = told ? guessBefore(i, in.b) : JSValue::undefined();
        bool own = false;  // read from the object itself (`Object.hasOwn`): the value is guessed below, the call checks it
        for (const ReadEntry& re : told ? decltype(ssaReadEntries(j)){} : ssaReadEntries(j)) {
            if (re.absent || re.watched || re.view)
                return nullptr;
            if (!re.holder) {
                own = true;
                continue;
            }
            const JSValue v = *re.holder->slotAt(re.index);
            if (!fv.isUndefined() && v != fv)
                return nullptr;
            fv = v;
        }
        if (own) {
            const JSValue base = guessBefore(j, r.b);
            if (!fv.isUndefined() || !isFunction(base))
                return nullptr;
            std::uint8_t attrs = 0;
            JSValue* slot = asObject(base)->findOwn(vm_, code_->atoms[r.c], &attrs);
            if (!slot || (attrs & attr::kAccessor))
                return nullptr;
            fv = *slot;
        }
        if (fv.isUndefined()) {
            const JSValue base = guessBefore(j, r.b);
            if (!isObject(base) || (asObject(base)->cls() != ObjClass::DataView && asObject(base)->cls() != ObjClass::Map &&
                                    asObject(base)->cls() != ObjClass::Set && asObject(base)->cls() != ObjClass::WeakMap &&
                                    asObject(base)->cls() != ObjClass::WeakSet))
                return nullptr;
            JSObject* p = asObject(base)->proto(vm_);
            std::uint8_t attrs = 0;
            JSValue* slot = p ? p->findOwn(vm_, code_->atoms[r.c], &attrs) : nullptr;
            if (!slot || (attrs & attr::kAccessor))
                return nullptr;
            fv = *slot;
        }
        if (!isFunction(fv))
            return nullptr;
        auto* f = static_cast<JSFunction*>(asObject(fv));
        if (!(f->flags & JSFunction::kNative) || otherRealm(vm_, f) || !f->rare())
            return nullptr;
        if (def_ && f->rare()->native == promiseResolveNative())
            return in.c == 1 ? f : nullptr;  // `Promise.resolve(v)`: `ssaPromiseCall`
        if (own)  // only `ssaHasOwnCall` checks the callee it is given against the one read
            return f->rare()->native == objectHasOwnNative() && in.c == 2 ? f : nullptr;
        if (def_ && (f->rare()->native == promiseThenNative() || f->rare()->native == promiseCatchNative()))
            return in.c <= (f->rare()->native == promiseThenNative() ? 2 : 1) ? f : nullptr;
        if (f->rare()->native == typedArraySetNative())
            return in.c <= 2 ? f : nullptr;  // `to.set(from)`, `to.set(from, at)`: `ssaTypedSetCall`
        if (f->rare()->native == tableGetNative() || f->rare()->native == tableHasNative()) {
            // `map.get(k)`, `map.has(k)`, `set.has(k)`, and the same of the weak ones: `ssaTableCall`.
            return in.c == 1 ? f : nullptr;
        }
        if (def_ && (f->rare()->native == tableSetNative() || f->rare()->native == tableDeleteNative())) {
            // `map.set(k, v)`, `set.add(k)`, `map.delete(k)`: `ssaTablePutCall`.
            const ObjClass cls = tableClassOf(f->rare()->nativeData);
            const bool pair = f->rare()->native == tableSetNative() && (cls == ObjClass::Map || cls == ObjClass::WeakMap);
            return in.c == (pair ? 2u : 1u) ? f : nullptr;
        }
        if (f->rare()->native == hasOwnPropertyNative())
            return in.c == 1 ? f : nullptr;  // `o.hasOwnProperty(k)`: `ssaHasOwnCall`
        if (f->rare()->native == objectHasOwnNative())
            return in.c == 2 ? f : nullptr;  // `Object.hasOwn(o, k)`: `ssaHasOwnCall`
        if (f->rare()->native != dataViewAccessNative())
            return nullptr;
        const auto bits = reinterpret_cast<std::intptr_t>(f->rare()->nativeData);
        const ElemKind k = ElemKind(bits & 255);
        const bool set = (bits & 256) != 0;
        if (k == ElemKind::BigInt64 || k == ElemKind::BigUint64 || k == ElemKind::Float16 || in.c < (set ? 2u : 1u))
            return nullptr;
        return f;
    }
    return nullptr;
}

extern "C" SCRIPT_JIT_ABI void scriptVmSsaMoveBytes(std::uint8_t* to, const std::uint8_t* from, std::size_t count)
{
    std::memmove(to, from, count);
}

/// `to.set(from, at)` where both are arrays of bytes (Uint8Array, and so a Buffer) and `from` fits at `at`: the callee
/// checked, the bytes moved here, with no call through the runtime. Anything else leaves, an empty source too (it may
/// be one whose buffer is gone, and the runtime says which).
void Baseline::ssaTypedSetCall(std::uint32_t i, JSFunction* f)
{
    const Ins& in = code_->code[i];
    holdValue(toJSValue(f));
    Label& bad = ssaExit(i);
    const std::uint32_t vf = name_[in.b], vo = name_[in.b + 1u], vs = name_[in.b + 2u];
    const std::uint32_t vi = in.c >= 2 ? name_[in.b + 3u] : ssa::kNone;
    if (!(sval_[vf].isConst && sval_[vf].bits == toJSValue(f).bits)) {
        loadValue(vf, RAX);
        a_.movImm(RCX, toJSValue(f).bits);
        a_.cmp(RAX, RCX);
        a_.jcc(CNE, bad);
    }
    // The place in rcx: an int32 not below zero.
    if (vi == ssa::kNone) {
        a_.movImm(RCX, 0);
    } else {
        const Reg index = ssaIndex(vi, bad);
        a_.test32(index, index);
        a_.jcc(CS, bad);
        a_.mov32(RCX, index);
    }
    auto bytes = [&](std::uint32_t v, Reg r) {
        loadValue(v, r);
        needObjV(v, r, bad);
        a_.cmpI8(mem(r, kHdrCls), std::uint8_t(ObjClass::TypedArray));
        a_.jcc(CNE, bad);
        a_.cmpI8(mem(r, kTypedKind), std::uint8_t(ElemKind::Uint8));
        a_.jcc(CNE, bad);
    };
    bytes(vs, RSI);
    bytes(vo, RDI);
    a_.mov32(RDX, mem(RSI, kTypedLength));
    a_.test32(RDX, RDX);
    a_.jcc(CE, bad);
    // at + count <= the target's length (which is 0 once its buffer is gone or too short for it).
    a_.alu(0, RDX, RCX);
    a_.mov32(RAX, mem(RDI, kTypedLength));
    a_.cmp(RDX, RAX);
    a_.jcc(CA, bad);
    a_.alu(5, RDX, RCX);
    a_.mov(RSI, mem(RSI, kTypedData));
    a_.mov(RDI, mem(RDI, kTypedData));
    a_.alu(0, RDI, RCX);
    const std::vector<int> keep = ssaLiveRegs();
    ssaSaveRegs(keep);
    a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmSsaMoveBytes));
    a_.callC(RAX);
    ssaRestoreRegs(keep);
    a_.movImm(RAX, kUndefined);
    ssaDef(i, kVNotCell);
}

/// The probe of a Map or a Set in place: the object (known to be one) in rdi, the key in rsi, the answer in rax at `done`; what it cannot
/// tell goes to `call`, or falls through to it. rcx, rdx and rdi are lost.
void Baseline::tableProbe(bool has, ObjClass cls, Label& call, Label& done)
{
    if (const TableLayout l = tableLayout(); l.ok) {
        // An int32 key, an object, or an atom (the usual string key): the probe here (`KeyIndex::find`). An entry whose key is
        // a double may be the same number, and one whose key is a string but no atom the same text: the call decides.
        Label miss, number, atom;
        a_.cmp(RSI, R14);
        a_.jcc(CAE, number);
        a_.test(RSI, R15);
        a_.jcc(CNE, call);
        a_.testI8(mem(RSI, 7), 0x80);  // (an object: it has values of its own where a string has its kind)
        a_.jcc(CNE, number);
        a_.cmpI8(mem(RSI, kGcKind), std::uint8_t(detail::CellKind::String));
        a_.jcc(CNE, call);
        a_.cmpI8(mem(RSI, kStrInterned), 0);
        a_.jcc(CE, call);
        a_.cmpI(mem(RSI, kStrHash), 0);
        a_.jcc(CE, call);
        a_.bind(number);
        a_.cmpI8(mem(RDI, kHdrCls), std::uint8_t(cls));
        a_.jcc(CNE, call);
        tableState(RDI, RCX, call);
        a_.mov(RDX, mem(RDI, l.slots + 8));
        a_.alu(5, RDX, mem(RDI, l.slots));
        a_.jcc(CE, miss);  // no index yet
        a_.shiftI(5, RDX, 2);
        a_.aluI(5, RDX, 1);  // the mask
        a_.test(RSI, R14);
        Label cellKey;
        a_.jcc(CE, cellKey);
        enum Key { Int, Text, Object };
        auto probe = [&](Key key) {
            const bool text = key == Text;
            Label loop, next;
            // (`KeyIndex::spread` of a number, of a string by the hash it keeps, or of an object by its address)
            if (text)
                a_.mov(RAX, mem(RSI, kStrHash));
            else if (key == Object)
                a_.mov(RAX, RSI);
            else
                a_.movsx32(RAX, RSI);
            if (!text) {
                a_.movImm(RCX, base::kGoldenRatio64);
                a_.imul64(RAX, RCX);
                a_.mov(RCX, RAX);
                a_.shiftI(5, RCX, 32);
                a_.xor_(RAX, RCX);
                a_.movImm(RCX, base::kGoldenRatio64);
                a_.imul64(RAX, RCX);
                a_.shiftI(5, RAX, 32);
            }
            a_.and_(RAX, RDX);
            a_.bind(loop);
            a_.mov(RCX, mem(RDI, l.slots));
            a_.mov32(RCX, mem(RCX, RAX, 4));
            a_.test32(RCX, RCX);
            a_.jcc(CE, miss);
            a_.aluI(5, RCX, 1);
            a_.shiftI(4, RCX, 5);
            a_.alu(0, RCX, mem(RDI, l.entries));
            a_.cmp(RSI, mem(RCX, l.key));
            a_.jcc(CNE, next);
            a_.cmpI8(mem(RCX, l.live), 0);
            a_.jcc(CE, next);
            if (has)
                a_.movImm(RAX, kTrue);
            else
                a_.mov(RAX, mem(RCX, l.value));
            a_.jmp(done);
            a_.bind(next);
            if (key != Object) {
                // Past a key that is another one for sure: a number, no double; a text, no string but an atom.
                Label on;
                a_.mov(RCX, mem(RCX, l.key));
                a_.test(RCX, text ? R15 : R14);
                a_.jcc(text ? CNE : CE, on);
                if (text) {
                    a_.testI8(mem(RCX, 7), 0x80);
                    a_.jcc(CNE, on);
                    a_.cmpI8(mem(RCX, kGcKind), std::uint8_t(detail::CellKind::String));
                    a_.jcc(CNE, on);
                    a_.cmpI8(mem(RCX, kStrInterned), 0);
                    a_.jcc(CE, call);  // (rdi is the state now: the call takes the object again)
                } else {
                    a_.cmp(RCX, R14);
                    a_.jcc(CB, call);
                }
                a_.bind(on);
            }
            a_.aluI(0, RAX, 1);
            a_.and_(RAX, RDX);
            a_.jmp(loop);
        };
        probe(Int);
        a_.bind(cellKey);
        a_.testI8(mem(RSI, 7), 0x80);
        a_.jcc(CE, atom);
        probe(Object);
        a_.bind(atom);
        probe(Text);
        a_.bind(miss);
        a_.movImm(RAX, has ? kFalse : kUndefined);
        a_.jmp(done);
    }
}

/// `map.get(key)`, `map.has(key)`, `set.has(key)` (`ssaViewCallee`): the callee checked, then a plain C call that looks the
/// key up and makes nothing, with the live registers kept: no frame, no way through the runtime. A receiver of another
/// class, a key it cannot hash as it is (`scriptVmSsaTableFind`): out, before anything has happened.
void Baseline::ssaTableCall(std::uint32_t i, JSFunction* f)
{
    const Ins& in = code_->code[i];
    holdValue(toJSValue(f));
    Label& bad = ssaExit(i);
    const std::uint32_t vf = name_[in.b], vo = name_[in.b + 1u], vk = name_[in.b + 2u];
    if (!(sval_[vf].isConst && sval_[vf].bits == toJSValue(f).bits)) {
        loadValue(vf, RAX);
        a_.movImm(RCX, toJSValue(f).bits);
        a_.cmp(RAX, RCX);
        a_.jcc(CNE, bad);
    }
    const bool has = f->rare()->native == tableHasNative();
    const ObjClass cls = tableClassOf(f->rare()->nativeData);
    loadValue(vo, RDI);
    needObjV(vo, RDI, bad);
    loadValue(vk, RSI);
    Label call, done;
    tableProbe(has, cls, call, done);
    a_.bind(call);
    loadValue(vo, RDI);
    loadValue(vk, RSI);
    a_.movImm(RDX, (std::uint64_t(cls) << 1) | (has ? 1u : 0u));
    const std::vector<int> keep = ssaLiveRegs();
    ssaSaveRegs(keep);
    a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmSsaTableFind));
    a_.callC(RAX);
    ssaRestoreRegs(keep);
    a_.movImm(RCX, JSValue::exception().bits);
    a_.cmp(RAX, RCX);
    a_.jcc(CE, bad);
    a_.bind(done);
    // (A value the table holds, borrowed as a read of a property is.)
    ssaDef(i, has ? std::uint8_t(kVBool | kVNotCell) : std::uint8_t(0));
}

/// Whether call `i` is one of `ssaPromiseCall`'s.
bool Baseline::ssaPromiseSite(std::uint32_t i) const
{
    JSFunction* f = viewOf_[i];
    return f && (f->rare()->native == promiseThenNative() || f->rare()->native == promiseCatchNative() || f->rare()->native == promiseResolveNative());
}

/// `p.then(f, r)`, `p.catch(r)`, `Promise.resolve(v)`: the callee checked, then a plain call that makes the promise
/// (`scriptVmSsaPromiseCall`). Where the program could see more than that: out, before anything has happened.
void Baseline::ssaPromiseCall(std::uint32_t i, JSFunction* f, const ssa::Bits& liveAfter)
{
    const Ins& in = code_->code[i];
    holdValue(toJSValue(f));
    Label& bad = ssaExit(i);
    const std::uint32_t vf = name_[in.b];
    if (!(sval_[vf].isConst && sval_[vf].bits == toJSValue(f).bits)) {
        loadValue(vf, RAX);
        a_.movImm(RCX, toJSValue(f).bits);
        a_.cmp(RAX, RCX);
        a_.jcc(CNE, bad);
    }
    // The runtime may collect: every live value gets an owner first, the arguments too.
    {
        std::vector<std::uint8_t> clobber(code_->nregs, 0);
        clobber[in.a] = 1;
        ssa::Bits keep = liveAfter;
        ssa::bitClear(keep, in.a);
        std::vector<unsigned> args;
        for (unsigned k = 1; k <= in.c + 1u; ++k)
            args.push_back(in.b + k);
        ssaSync(args, keep, clobber);
        if (ssaFailed_)
            return;
    }
    exitAt_ = -1;
    Label& failed = ssaExit(i);
    exitAt_ = -1;
    loadValue(name_[in.b + 1u], RDX);
    if (in.c >= 1)
        loadValue(name_[in.b + 2u], RCX);
    else
        a_.movImm(RCX, kUndefined);
    const std::vector<int> keepRegs = ssaLiveRegs();
    ssaSaveRegs(keepRegs);
    if (in.c >= 2)  // (r8 may hold a live value: only now)
        loadValue(name_[in.b + 3u], R8);
    else
        a_.movImm(R8, kUndefined);
    a_.mov(RDI, R12);
    a_.movImm(RSI, reinterpret_cast<std::uint64_t>(f));
    a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmSsaPromiseCall));
    a_.callC(RAX);
    ssaRestoreRegs(keepRegs);
    a_.test(RAX, RAX);
    a_.jcc(CE, failed);
    a_.mov(R(in.a), RAX);
    ssaDef(i, kVObj);
    frame_[in.a] = ssa_->defBase[i];
}

/// Whether call `i` is one of `ssaTablePutCall`'s.
bool Baseline::ssaTablePut(std::uint32_t i) const
{
    JSFunction* f = viewOf_[i];
    return f && (f->rare()->native == tableSetNative() || f->rare()->native == tableDeleteNative());
}

/// `map.set(k, v)`, `set.add(k)`, `map.delete(k)` and the same of the weak ones: the callee checked, then a plain C call that
/// changes the table with the live registers kept (`scriptVmSsaTablePut`). What that does not do: out, before anything has
/// happened.
void Baseline::ssaTablePutCall(std::uint32_t i, JSFunction* f)
{
    const Ins& in = code_->code[i];
    holdValue(toJSValue(f));
    Label& bad = ssaExit(i);
    const std::uint32_t vf = name_[in.b];
    if (!(sval_[vf].isConst && sval_[vf].bits == toJSValue(f).bits)) {
        loadValue(vf, RAX);
        a_.movImm(RCX, toJSValue(f).bits);
        a_.cmp(RAX, RCX);
        a_.jcc(CNE, bad);
    }
    const bool remove = f->rare()->native == tableDeleteNative();
    loadValue(name_[in.b + 1u], RDI);
    loadValue(name_[in.b + 2u], RSI);
    if (in.c == 2)
        loadValue(name_[in.b + 3u], RDX);
    else
        a_.movImm(RDX, kUndefined);
    a_.movImm(RCX, (std::uint64_t(tableClassOf(f->rare()->nativeData)) << 1) | (remove ? 1u : 0u));
    const std::vector<int> keep = ssaLiveRegs();
    ssaSaveRegs(keep);
    a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmSsaTablePut));
    a_.callC(RAX);
    ssaRestoreRegs(keep);
    a_.movImm(RCX, JSValue::exception().bits);
    a_.cmp(RAX, RCX);
    a_.jcc(CE, bad);
    ssaDef(i, remove ? std::uint8_t(kVBool | kVNotCell) : std::uint8_t(0));
}

/// `o.hasOwnProperty(k)`, `Object.hasOwn(o, k)` (`ssaViewCallee`): the callee checked, then a plain C call that answers from the object's shape
/// or dictionary with the live registers kept. What `scriptVmSsaHasOwn` cannot answer as it is (an index, a key to
/// convert, a proxy, an object with elements): out, before anything has happened.
void Baseline::ssaHasOwnCall(std::uint32_t i, JSFunction* f)
{
    const Ins& in = code_->code[i];
    holdValue(toJSValue(f));
    Label& bad = ssaExit(i);
    // `o.hasOwnProperty(k)` has the object as its receiver, `Object.hasOwn(o, k)` as its first argument
    const std::uint32_t at = in.b + 1u + (f->rare()->native == objectHasOwnNative() ? 1u : 0u);
    const std::uint32_t vf = name_[in.b], vo = name_[at], vk = name_[at + 1u];
    if (!(sval_[vf].isConst && sval_[vf].bits == toJSValue(f).bits)) {
        loadValue(vf, RAX);
        a_.movImm(RCX, toJSValue(f).bits);
        a_.cmp(RAX, RCX);
        a_.jcc(CNE, bad);
    }
    loadValue(vo, RSI);
    loadValue(vk, RDX);
    a_.mov(RDI, R12);
    const std::vector<int> keep = ssaLiveRegs();
    ssaSaveRegs(keep);
    a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmSsaHasOwn));
    a_.callC(RAX);
    ssaRestoreRegs(keep);
    a_.movImm(RCX, JSValue::exception().bits);
    a_.cmp(RAX, RCX);
    a_.jcc(CE, bad);
    ssaDef(i, std::uint8_t(kVBool | kVNotCell));
}

/// `a.push(v)` (one argument) or `a.pop()` where the method read is the built-in one on a prototype (its cache).
JSFunction* Baseline::ssaArrayCallee(std::uint32_t i)
{
    const Ins& in = code_->code[i];
    if (ssaOn_ < 2 || in.opcode() != Op::Call || in.c > 1 || (i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed)))
        return nullptr;
    if (i == toldAt_) {
        auto* const f = static_cast<JSFunction*>(asObject(guessBefore(i, in.b)));
        return f->rare() && f->rare()->native == (in.c == 1 ? arrayPushNative() : arrayPopNative()) ? f : nullptr;
    }
    for (std::uint32_t j = i; (j = writerBefore(j, in.b)) != ~0u;) {
        const Ins& r = code_->code[j];
        if (r.opcode() != Op::GetProp || r.a != in.b)
            return nullptr;
        JSValue fv = JSValue::undefined();
        for (const ReadEntry& re : ssaReadEntries(j)) {
            if (!re.holder || re.absent)
                return nullptr;
            const JSValue v = *re.holder->slotAt(re.index);
            if (!fv.isUndefined() && v != fv)
                return nullptr;
            fv = v;
        }
        if (!isFunction(fv))
            return nullptr;
        auto* f = static_cast<JSFunction*>(asObject(fv));
        if (!(f->flags & JSFunction::kNative) || otherRealm(vm_, f) || !f->rare())
            return nullptr;
        return f->rare()->native == (in.c == 1 ? arrayPushNative() : arrayPopNative()) ? f : nullptr;
    }
    return nullptr;
}

/// A push of the value in rdi onto the array in rsi (known to be an object), or a pop from it: the answer in rax. What it does not do goes
/// to `cold` with nothing changed. rcx, rdx, rdi, xmm0 and xmm1 are lost.
void Baseline::arrayPushPop(std::uint32_t i, bool push, Label& cold)
{
    // (rsi the array; nothing below calls out before the join, so the registers stay as they are.)
    Label ints, done;
    if (push) {
        // (A store behind the last element: a setter of a prototype at that index takes it.)
        if (!plainHoleGuard(RDX, cold, i, RSI))
            a_.jmp(cold);
        a_.mov(RAX, RDI);
        a_.cmpI8(mem(RSI, kHdrCls), std::uint8_t(ObjClass::IntArray));
        a_.jcc(CE, ints);
        {
            // An array of doubles: a number (not a NaN, which the runtime stores) as a double, behind the last.
            Label notNums, dbl, have;
            a_.cmpI8(mem(RSI, kHdrCls), std::uint8_t(ObjClass::NumArray));
            a_.jcc(CNE, notNums);
            a_.test(RAX, R14);
            a_.jcc(CE, cold);
            a_.cmp(RAX, R14);
            a_.jcc(CB, dbl);
            a_.cvtsi2sd32(0, RAX);
            a_.jmp(have);
            a_.bind(dbl);
            a_.mov(RDX, RAX);
            a_.sub(RDX, RBP);
            a_.movqToX(0, RDX);
            a_.ucomisd(0, 0);
            a_.jcc(CP, cold);
            a_.bind(have);
            a_.mov32(RCX, mem(RSI, kArrayLength));
            a_.alu32(7, RCX, mem(RSI, kArrayCapacity));
            a_.jcc(CAE, cold);
            a_.aluI32(7, RCX, 0x7ffffffe);
            a_.jcc(CA, cold);
            a_.mov(RDX, mem(RSI, kArrayElems));
            a_.movsdStore(mem(RDX, RCX, 8), 0);
            a_.aluI32(0, RCX, 1);
            a_.mov32(mem(RSI, kArrayLength), RCX);
            a_.jmp(done);
            a_.bind(notNums);
        }
        a_.cmpI8(mem(RSI, kHdrCls), std::uint8_t(ObjClass::Array));
        a_.jcc(CNE, cold);
        a_.testI8(mem(RSI, kHdrFlags), std::uint8_t(cellflags::kFrozen | cellflags::kNotExtensible));
        a_.jcc(CNE, cold);
        for (const bool values : {true, false}) {
            if (!values) {
                a_.bind(ints);
                needInt(RAX, cold);
            }
            a_.mov32(RCX, mem(RSI, kArrayLength));
            a_.alu32(7, RCX, mem(RSI, kArrayCapacity));
            a_.jcc(CAE, cold);
            a_.aluI32(7, RCX, 0x7ffffffe);
            a_.jcc(CA, cold);
            if (values) {
                Label stored;
                retain(RAX);
                a_.test(RAX, R14);
                a_.jcc(CE, stored);
                packAt(RSI, RCX);
                a_.bind(stored);
            }
            a_.mov(RDX, mem(RSI, kArrayElems));
            a_.mov(mem(RDX, RCX, 8), RAX);
            a_.aluI32(0, RCX, 1);
            a_.mov32(mem(RSI, kArrayLength), RCX);
            if (values)
                a_.jmp(done);
        }
        a_.bind(done);
        a_.mov32(RAX, RCX);
        a_.or_(RAX, R14);
    } else {
        a_.mov32(RCX, mem(RSI, kArrayLength));
        a_.test32(RCX, RCX);
        a_.jcc(CE, cold);
        a_.aluI32(5, RCX, 1);
        {
            // As the template: the native's way when a burst left the buffer mostly empty (`shrinkIfIdle`).
            Label keep;
            a_.mov32(RAX, RCX);
            a_.aluI32(4, RAX, 63);
            a_.jcc(CNE, keep);
            a_.cmpI32(mem(RSI, kArrayCapacity), 64);
            a_.jcc(CB, keep);
            a_.mov32(RAX, RCX);
            a_.shiftI32(4, RAX, 2);
            a_.alu32(7, RAX, mem(RSI, kArrayCapacity));
            a_.jcc(CBE, cold);
            a_.bind(keep);
        }
        a_.mov(RDX, mem(RSI, kArrayElems));
        a_.cmpI8(mem(RSI, kHdrCls), std::uint8_t(ObjClass::IntArray));
        a_.jcc(CE, ints);
        {
            // An array of doubles: the element boxed as `JSValue::boxNumber` makes it (an int32 when it is one).
            Label notNums, real, number;
            a_.cmpI8(mem(RSI, kHdrCls), std::uint8_t(ObjClass::NumArray));
            a_.jcc(CNE, notNums);
            a_.mov(RAX, mem(RDX, RCX, 8));
            a_.movImm(RDI, JSArray::kNumHole);
            a_.cmp(RAX, RDI);
            a_.jcc(CE, cold);
            a_.mov32(mem(RSI, kArrayLength), RCX);
            a_.movqToX(0, RAX);
            a_.cvttsd2si32(RAX, 0);
            a_.cvtsi2sd32(1, RAX);
            a_.ucomisd(0, 1);
            a_.jcc(CNE, real);
            a_.jcc(CP, real);
            {
                Label nonZero;
                a_.test32(RAX, RAX);
                a_.jcc(CNE, nonZero);
                a_.movqFromX(RDX, 0);
                a_.test(RDX, RDX);
                a_.jcc(CNE, real);  // the negative zero
                a_.bind(nonZero);
            }
            a_.mov32(RAX, RAX);
            a_.or_(RAX, R14);
            a_.jmp(done);
            a_.bind(real);
            a_.movqFromX(RAX, 0);
            a_.ucomisd(0, 0);
            a_.jcc(CNP, number);
            a_.movImm(RAX, kCanonicalNaN);
            a_.bind(number);
            a_.add(RAX, RBP);
            a_.jmp(done);
            a_.bind(notNums);
        }
        a_.cmpI8(mem(RSI, kHdrCls), std::uint8_t(ObjClass::Array));
        a_.jcc(CNE, cold);
        a_.testI8(mem(RSI, kHdrFlags), std::uint8_t(cellflags::kFrozen | cellflags::kNotExtensible));
        a_.jcc(CNE, cold);
        a_.mov(RAX, mem(RDX, RCX, 8));
        a_.cmpI(RAX, std::int32_t(kHole));
        a_.jcc(CE, cold);
        a_.mov32(mem(RSI, kArrayLength), RCX);
        unpackAt(RSI, RCX);
        a_.jmp(done);
        a_.bind(ints);
        a_.mov(RAX, mem(RDX, RCX, 8));
        a_.cmpI(RAX, std::int32_t(kHole));
        a_.jcc(CE, cold);
        a_.mov32(mem(RSI, kArrayLength), RCX);
        a_.bind(done);
    }
}

/// `a.push(v)`, `a.pop()` (`ssaArrayCallee`): the callee checked, then done here on an array of values or of int32s with
/// room (push) or an element there (pop), as the baseline template does; anything else (growth, another kind or class,
/// a frozen array, a hole, a popped cell nothing else holds that is a string) calls the native out of line with the frame written (`jitArrayPushPop`).
void Baseline::ssaArrayCall(std::uint32_t i, JSFunction* f, const ssa::Bits& liveAfter)
{
    const Ins& in = code_->code[i];
    const bool push = in.c == 1;
    holdValue(toJSValue(f));
    Label& bad = ssaExit(i);
    const std::uint32_t vf = name_[in.b], vo = name_[in.b + 1u];
    const std::uint32_t vx = push ? name_[in.b + 2u] : ssa::kNone;
    if (!(sval_[vf].isConst && sval_[vf].bits == toJSValue(f).bits)) {
        loadValue(vf, RAX);
        a_.movImm(RCX, toJSValue(f).bits);
        a_.cmp(RAX, RCX);
        a_.jcc(CNE, bad);
    }
    loadValue(vo, RSI);
    needObjV(vo, RSI, bad);
    Label& cold = coldLabels_.emplace_back();
    Label& join = coldLabels_.emplace_back();
    const std::vector<std::uint32_t> frameBefore = frame_;
    ssaColdCall(i, &helperThunk<jitArrayPushPop>, liveAfter, cold, join);
    if (ssaFailed_)
        return;
    const std::vector<std::uint32_t> frameAfter = frame_;
    frame_ = frameBefore;
    if (push)
        loadValue(vx, RDI);
    arrayPushPop(i, push, cold);
    // (What the value is known to be holds on both ways: the native's push answers a number, its pop anything.)
    ssaDef(i, push ? std::uint8_t(kVNotCell) : std::uint8_t(0));
    a_.bind(join);
    frame_ = frameAfter;
    ssaForgetShapes();
}

/// `view.getFloat64(i, little)` and the others (`ssaViewCallee`): the callee checked, a DataView that does not follow its
/// buffer's size, an index in it, the bytes read or written here. Anything else leaves.
void Baseline::ssaViewCall(std::uint32_t i, JSFunction* f)
{
    if (f->rare()->native == typedArraySetNative()) {
        ssaTypedSetCall(i, f);
        return;
    }
    if (f->rare()->native == tableGetNative() || f->rare()->native == tableHasNative()) {
        ssaTableCall(i, f);
        return;
    }
    if (ssaTablePut(i)) {
        ssaTablePutCall(i, f);
        return;
    }
    if (f->rare()->native == hasOwnPropertyNative() || f->rare()->native == objectHasOwnNative()) {
        ssaHasOwnCall(i, f);
        return;
    }
    const Ins& in = code_->code[i];
    holdValue(toJSValue(f));
    Label& bad = ssaExit(i);
    const auto bits = reinterpret_cast<std::intptr_t>(f->rare()->nativeData);
    const ElemKind kind = ElemKind(bits & 255);
    const bool set = (bits & 256) != 0;
    const int size = int(kElemSize[std::size_t(kind)]);
    const bool flt = kind == ElemKind::Float32 || kind == ElemKind::Float64;
    const std::uint32_t vf = name_[in.b], vo = name_[in.b + 1u], vi = name_[in.b + 2u];
    const std::uint32_t vx = set ? name_[in.b + 3u] : ssa::kNone;
    const unsigned littleAt = set ? 3u : 2u;
    const std::uint32_t vl = in.c > littleAt - 1 ? name_[in.b + 1u + littleAt] : ssa::kNone;
    if (!(sval_[vf].isConst && sval_[vf].bits == toJSValue(f).bits)) {
        loadValue(vf, RAX);
        a_.movImm(RCX, toJSValue(f).bits);
        a_.cmp(RAX, RCX);
        a_.jcc(CNE, bad);
    }
    // The order: a constant, or a boolean at run time (anything else leaves).
    int little = 0;  // 1 little, -1 big, 0 in rdi (0 big)
    if (vl == ssa::kNone) {
        little = -1;
    } else if (sval_[vl].isConst) {
        const JSValue k = JSValue::raw(sval_[vl].bits);
        if (!k.isBool()) {
            a_.jmp(bad);
            return;
        }
        little = k.asBool() ? 1 : -1;
    } else {
        loadValue(vl, RDI);
        a_.mov(RDX, RDI);
        a_.aluI(4, RDX, -2);
        a_.cmpI(RDX, std::int32_t(kFalse));
        a_.jcc(CNE, bad);
        a_.aluI32(4, RDI, 1);
    }
    // The value to store, first (it may leave), kept in xmm0 meanwhile.
    if (set) {
        if (flt) {
            loadF64(vx, 0, &bad);
            if (kind == ElemKind::Float32)
                a_.cvtsd2ss(0, 0);
        } else {
            loadToInt32(vx, RAX, bad);
            a_.movqToX(0, RAX);
        }
    }
    const Reg index = ssaIndex(vi, bad);
    a_.test32(index, index);
    a_.jcc(CS, bad);
    const Reg o = valueReg(vo);
    needObjV(vo, o, bad);
    a_.cmpI8(mem(o, kHdrCls), std::uint8_t(ObjClass::DataView));
    a_.jcc(CNE, bad);
    a_.testI8(mem(o, kHdrFlags), cellflags::kHasRare);
    a_.jcc(CE, bad);
    a_.mov(RSI, mem(o, kObjSlots));
    a_.mov(RSI, mem(RSI, -16));
    a_.mov(RSI, mem(RSI, kRareExt));  // the ViewState
    a_.cmpI8(mem(RSI, kViewTracking), 0);
    a_.jcc(CNE, bad);
    // index + size <= length, the view within its buffer, the buffer there.
    a_.mov32(RDX, index);
    a_.aluI(0, RDX, size);
    a_.mov32(RAX, mem(RSI, kViewLength));
    a_.cmp(RDX, RAX);
    a_.jcc(CA, bad);
    a_.mov(RDX, mem(RSI, kViewBuffer));
    a_.test(RDX, R15);
    a_.jcc(CNE, bad);
    a_.mov(RDX, mem(RDX, kObjSlots));
    a_.mov(RDX, mem(RDX, -16));
    a_.mov(RDX, mem(RDX, kRareExt));  // the BufferState
    a_.cmpI8(mem(RDX, kBufferDetached), 0);
    a_.jcc(CNE, bad);
    a_.mov32(RSI, mem(RSI, kViewOffset));
    a_.alu(0, RAX, RSI);
    a_.alu(7, RAX, mem(RDX, kBufferSize));
    a_.jcc(CA, bad);
    a_.mov(RDX, mem(RDX, kBufferData));
    a_.alu(0, RDX, RSI);
    const Mem place = ssaIndexed(RDX, index, 1);
    auto order = [&](Reg r) {
        if (size == 1 || little == 1)
            return;
        if (little == -1) {
            a_.bswap(r, size);
            return;
        }
        Label keep;
        a_.test32(RDI, RDI);
        a_.jcc(CNE, keep);
        a_.bswap(r, size);
        a_.bind(keep);
    };
    if (set) {
        if (size == 4)
            a_.movdFromX(RAX, 0);
        else
            a_.movqFromX(RAX, 0);
        order(RAX);
        switch (size) {
        case 1: a_.mov8(place, RAX); break;
        case 2: a_.mov16(place, RAX); break;
        case 4: a_.mov32(place, RAX); break;
        default: a_.mov(place, RAX); break;
        }
        a_.movImm(RAX, kUndefined);
        ssaDef(i, kVNotCell);
        return;
    }
    switch (size) {
    case 1: if (kind == ElemKind::Int8) a_.movsx8(RAX, place); else a_.movzx8(RAX, place); break;
    case 2: a_.movzx16(RAX, place); break;
    case 4: a_.mov32(RAX, place); break;
    default: a_.mov(RAX, place); break;
    }
    order(RAX);
    const std::uint32_t def = ssa_->defBase[i];
    if (flt) {
        if (kind == ElemKind::Float32) {
            a_.movdToX(0, RAX);
            a_.cvtss2sd(0, 0);
        } else {
            a_.movqToX(0, RAX);
        }
        boxNumber0();
        ssaDef(i, kVNotCell);
        return;
    }
    if (kind == ElemKind::Uint32) {
        a_.mov32(RAX, RAX);
        a_.cvtsi2sd64(0, RAX);
        boxNumber0();
        ssaDef(i, kVNotCell);
        return;
    }
    if (kind == ElemKind::Int16)
        a_.sext16(RAX);
    if (sval_[def].rep == kRepI32) {
        ssaDefI32(i);
    } else {
        a_.mov32(RAX, RAX);
        a_.or_(RAX, R14);
        ssaDef(i, kVInt | kVNotCell);
    }
}

bool Baseline::ssaLengthSite(std::uint32_t i) const
{
    const Ins& in = code_->code[i];
    return ssaOn_ >= 2 && in.opcode() == Op::GetProp && in.c < code_->atoms.size() && code_->atoms[in.c] == vm_.atoms.length &&
           ssaReadEntries(i).empty() && !(i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed));
}

void Baseline::ssaLength(std::uint32_t i)
{
    const Ins& in = code_->code[i];
    if (ssaHoisted_[i]) {
        // Read on the way into the loop (`LoopGuards::kLenIndex`): an int32 in the place of the read's value.
        const std::uint32_t d = ssa_->defBase[i];
        name_[in.a] = d;
        if (sval_[d].rep == kRepF64) {
            vDef_[d] = vKnown_[d] = kVNotCell;
            if (vTame_[d] == 0)
                vTame_[d] = 1;
        } else {
            vDef_[d] = vKnown_[d] = kVInt | kVNotCell;
        }
        return;
    }
    const std::uint32_t v = name_[in.b];
    Label& bad = ssaExit(i);
    Label notString, done;
    loadValue(v, RAX);
    if (ssaStrKnown(v)) {
        a_.mov32(RAX, mem(RAX, kStrLength));
        if (sval_[ssa_->defBase[i]].rep == kRepI32) {
            ssaDefI32(i);
        } else {
            a_.or_(RAX, R14);
            ssaDef(i, kVInt | kVNotCell);
        }
        return;
    }
    // A typed array whose `length` is %TypedArray%.prototype's getter, through a prototype the runtime has found so
    // (`VM::typedLengthProto`; a constant's own): watched, so this code leaves once that changes. A constant one of a
    // shape with no names is that shape.
    JSObject* typedProto = nullptr;
    std::uint32_t typedShape = 0;
    if (sval_[v].isConst && isObject(JSValue::raw(sval_[v].bits)) && asObject(JSValue::raw(sval_[v].bits))->cls() == ObjClass::TypedArray) {
        const JSObject* k = asObject(JSValue::raw(sval_[v].bits));
        const Shape* ks = vm_.shapeById(k->h.shape);
        if (ks->count == 0 && !ks->isDictionary() && vm_.typedLengthSlow(ks->proto) && vm_.typedLengthKnown(ks->proto)) {
            typedShape = k->h.shape;
            typedProto = ks->proto;
        }
    }
    if (!typedProto && vm_.typedLengthKnown(vm_.typedLengthProto[0]))
        typedProto = vm_.typedLengthProto[0];
    if (typedProto) {
        vm_.restOnChain(typedProto);
        ssaEpochCheck(i);  // (where every way passes: what follows takes the epoch for checked)
    }
    if (typedShape) {
        // A constant whose bytes stay where they are (`ssaKnownTyped`): its length too, while the epoch stands (a buffer
        // detached or resized moves it). Only a name of its own would change what `length` reads.
        auto* t = static_cast<JSTypedArray*>(asObject(JSValue::raw(sval_[v].bits)));
        if (ssaKnownTyped(v, t->kind) && t->length <= 0x7FFFFFFFu) {
            a_.cmpI32(mem(RAX, 0), std::int32_t(typedShape));
            a_.jcc(CNE, bad);
            vm_.restOnBytes(t);
            a_.movImm(RAX, t->length);
            if (sval_[ssa_->defBase[i]].rep == kRepI32) {
                ssaDefI32(i);
            } else {
                a_.or_(RAX, R14);
                ssaDef(i, kVInt | kVNotCell);
            }
            return;
        }
    }
    if ((sval_[v].isConst && isObject(JSValue::raw(sval_[v].bits)) && asObject(JSValue::raw(sval_[v].bits))->cls() == ObjClass::Array) ||
        known(v, kVArray) || known(v, kVIntArr) || known(v, kVNumArr)) {
        // A constant array: an array it stays (of int32s, doubles or values, its elements where `length` is). Or a
        // value known for an array here (an element read before, a loop's check on the way in). Either may have become
        // sparse since (`makeSparse`): its `length` is not in the cell then.
        a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::SparseArray));
        a_.jcc(CE, bad);
        a_.mov32(RAX, mem(RAX, kArrayLength));
        a_.test32(RAX, RAX);
        a_.jcc(CS, bad);  // past int32
        if (sval_[ssa_->defBase[i]].rep == kRepI32) {
            ssaDefI32(i);
        } else {
            a_.or_(RAX, R14);
            ssaDef(i, kVInt | kVNotCell);
        }
        return;
    }
    // The typed array in rax has no name of its own and the prototype whose `length` is the getter: its shape is the one
    // such an array is made with (one compare), or is looked at (no name, no dictionary, that prototype).
    // (A value known for a typed array of one kind: that kind's prototype, when it is one of the two the runtime knows.)
    if (typedProto && known(v, kVTyped) && typedKind_[v] < std::size(vm_.protos.typedArrays))
        if (JSObject* kp = vm_.protos.typedArrays[typedKind_[v]]; vm_.typedLengthKnown(kp)) {
            typedProto = kp;
            vm_.restOnChain(kp);
        }
    std::uint32_t siteShape = 0;
    if (typedProto) {
        // (The shape a typed array of that prototype is made with, `VM::newTypedArray`.)
        const Shape* ss = vm_.rootShapeFor(typedProto, 0);
        if (ss && ss->count == 0 && !ss->isDictionary() && ss->proto == typedProto)
            siteShape = ss->id;
    }
    auto typedShapeCheck = [&]() {
        Label plain;
        const Shape* vs = vShape_[v] ? vm_.shapeById(vShape_[v]) : nullptr;
        if (!(vs && vs->id == vShape_[v] && vs->count == 0 && !vs->isDictionary() && vs->proto == typedProto)) {
            // (else its shape is known here)
            if (typedShape) {
                a_.cmpI32(mem(RAX, 0), std::int32_t(typedShape));
                a_.jcc(CE, plain);
            }
            if (siteShape && siteShape != typedShape) {
                a_.cmpI32(mem(RAX, 0), std::int32_t(siteShape));
                a_.jcc(CE, plain);
            }
            a_.mov32(RCX, mem(RAX, 0));
            a_.aluI32(4, RCX, std::int32_t(kShapeIndexMask));
            a_.movImm(RDX, reinterpret_cast<std::uint64_t>(vm_.shapeTable()));
            a_.mov(RCX, mem(RDX, RCX, 8));
            a_.cmpI32(mem(RCX, kShapeCount), 0);
            a_.jcc(CNE, bad);
            a_.testI8(mem(RCX, kShapeFlags), Shape::kDictionary);
            a_.jcc(CNE, bad);
            a_.movImm(RDX, reinterpret_cast<std::uint64_t>(typedProto));
            a_.cmp(RDX, mem(RCX, kShapeProto));
            a_.jcc(CNE, bad);
        }
        a_.bind(plain);
    };
    if (typedProto && known(v, kVTyped)) {
        // A value known for a typed array here (an element read before, a loop's check on the way in).
        typedShapeCheck();
        a_.mov32(RAX, mem(RAX, kTypedLength));
        a_.test32(RAX, RAX);
        a_.jcc(CS, bad);  // past int32
        if (sval_[ssa_->defBase[i]].rep == kRepI32) {
            ssaDefI32(i);
        } else {
            a_.or_(RAX, R14);
            ssaDef(i, kVInt | kVNotCell);
        }
        return;
    }
    a_.test(RAX, R15);
    a_.jcc(CNE, bad);  // no cell
    a_.testI8(mem(RAX, 7), 0x80);
    a_.jcc(CNE, notString);
    a_.cmpI8(mem(RAX, kGcKind), std::uint8_t(detail::CellKind::String));
    a_.jcc(CNE, notString);
    a_.mov32(RAX, mem(RAX, kStrLength));
    a_.jmp(done);
    a_.bind(notString);
    needObject(RAX, bad);  // on this way only: nothing is known of the value after it
    Label typed, length;
    {
        Label array;
        a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Array));
        a_.jcc(CE, array);
        a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Arguments));
        a_.jcc(CE, array);  // (its length as the runtime reads it, `hasElems`)
        if (typedProto) {
            a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::TypedArray));
            a_.jcc(CE, typed);
        }
        a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::IntArray));
        a_.jcc(CB, bad);  // (an array of int32s or of doubles has the classes from there up)
        a_.bind(array);
    }
    a_.mov32(RAX, mem(RAX, kArrayLength));
    if (typedProto) {
        a_.jmp(length);
        a_.bind(typed);
        typedShapeCheck();
        a_.mov32(RAX, mem(RAX, kTypedLength));
        a_.bind(length);
    }
    a_.test32(RAX, RAX);
    a_.jcc(CS, bad);  // past int32
    a_.bind(done);
    if (sval_[ssa_->defBase[i]].rep == kRepI32) {
        ssaDefI32(i);
    } else {
        a_.or_(RAX, R14);
        ssaDef(i, kVInt | kVNotCell);
    }
}

JSObject* Baseline::ssaPrimitiveProto(std::uint32_t i) const
{
    if (vm_.protos.number && i + 1 < n_ && code_->code[i + 1].opcode() == Op::Cache && code_->code[i + 1].a != kNoCache) {
        const InlineCache& ic = code_->caches[code_->code[i + 1].a];
        if (ic.shape != 0 && !ic.holder && !ic.pad && ic.next == 0 && ic.shape == vm_.protos.number->h.shape)
            return vm_.protos.number;
    }
    return vm_.protos.string;
}

std::int32_t Baseline::ssaStringProtoIndex(std::uint32_t i) const
{
    const Ins& in = code_->code[i];
    if (ssaOn_ < 2 || in.opcode() != Op::GetProp || !ssaReadEntries(i).empty() || !vm_.protos.string ||
        (i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed)) || code_->atoms[in.c] == vm_.atoms.length)
        return -1;
    JSObject* sp = ssaPrimitiveProto(i);
    // (The shape that dictionaries share stays when a name goes, and the slots behind it move.)
    if (const Shape* const s = sp->shapeOf(vm_); s->isDictionary() && !(s->flags & Shape::kCachedDict))
        return -1;
    std::uint8_t attrs = 0;
    JSValue* slot = sp->findOwn(vm_, code_->atoms[in.c], &attrs);
    if (!slot || (attrs & attr::kAccessor) || !isFunction(*slot))
        return -1;
    JSValue* inl = sp->inl();
    if (slot >= inl && slot < inl + sp->h.aux)
        return std::int32_t(slot - inl);
    return sp->slots && slot >= sp->slots ? std::int32_t(sp->h.aux + (slot - sp->slots)) : -1;
}

/// `ssaStringProtoIndex`: the base checked to be a string (or a number, for `Number.prototype`) and the prototype to have
/// the shape it had, its slot read.
void Baseline::ssaStringProtoRead(std::uint32_t i, std::uint32_t index)
{
    const Ins& in = code_->code[i];
    JSObject* sp = ssaPrimitiveProto(i);
    holdValue(toJSValue(sp));
    Label& bad = ssaExit(i);
    const std::uint32_t vb = name_[in.b];
    if (sp == vm_.protos.string && protoKnown_[i]) {
        // (The loop checked the prototype and its slot on the way in.)
        if (!ssaStrKnown(vb)) {
            loadValue(vb, RSI);
            needString(RSI, bad);
        }
        JSValue* inl = sp->inl();
        const JSValue held = index < sp->h.aux ? inl[index] : sp->slots[index - sp->h.aux];
        holdValue(held);
        a_.movImm(RAX, held.bits);
        ssaDef(i, kVObj);
        return;
    }
    if (sp == vm_.protos.string) {
        if (!ssaStrKnown(vb)) {
            loadValue(vb, RSI);
            needString(RSI, bad);
        }
    } else if (!(known(vb, kVInt) || (!sval_[vb].isConst && sval_[vb].rep != kRepTagged) ||
                 (sval_[vb].isConst && JSValue::raw(sval_[vb].bits).isNumber()))) {
        loadValue(vb, RSI);
        needNumber(RSI, bad);
    }
    a_.movImm(RAX, toJSValue(sp).bits);
    a_.cmpI32(mem(RAX, 0), std::int32_t(sp->h.shape));
    a_.jcc(CNE, bad);
    a_.mov(RAX, slotMem(sp->h.shape, index));
    ssaDef(i, kVObj);
}

JSFunction* Baseline::ssaCharCodeCallee(std::uint32_t i)
{
    const Ins& in = code_->code[i];
    if (ssaOn_ < 2 || in.opcode() != Op::Call || in.c != 1 || (i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed)) ||
        !vm_.protos.string)
        return nullptr;
    const auto take = [&](JSFunction* f) -> JSFunction* {
        if (!(f->flags & JSFunction::kNative) || otherRealm(vm_, f) || !f->rare() ||
            !(f->rare()->native == stringCodePointNative() || f->rare()->native == stringCompareNative() ||
              (f->rare()->native == stringCharNative() && f->rare()->nativeData == reinterpret_cast<void*>(1))))
            return nullptr;
        return f;
    };
    if (i == toldAt_)
        return take(static_cast<JSFunction*>(asObject(guessBefore(i, in.b))));
    for (std::uint32_t j = i; (j = writerBefore(j, in.b)) != ~0u;) {
        const Ins& r = code_->code[j];
        if (r.opcode() != Op::GetProp || r.a != in.b)
            return nullptr;
        std::uint8_t attrs = 0;
        JSValue* slot = vm_.protos.string->findOwn(vm_, code_->atoms[r.c], &attrs);
        return slot && !(attrs & attr::kAccessor) && isFunction(*slot) ? take(static_cast<JSFunction*>(asObject(*slot))) : nullptr;
    }
    return nullptr;
}

/// `s.charCodeAt(i)` (or `codePointAt`) of `ssaCharCodeCallee`: the callee checked, a flat string and an index within it,
/// the character read here. Anything else leaves.
void Baseline::ssaCharCode(std::uint32_t i, JSFunction* f)
{
    const Ins& in = code_->code[i];
    holdValue(toJSValue(f));
    Label& bad = ssaExit(i);
    if (!ssaCalleeKnown(name_[in.b], f)) {
        loadValue(name_[in.b], RAX);
        a_.movImm(RCX, toJSValue(f).bits);
        a_.cmp(RAX, RCX);
        a_.jcc(CNE, bad);
    }
    loadValue(name_[in.b + 1u], RSI);
    needStringV(name_[in.b + 1u], RSI, bad);
    if (f->rare()->native == stringCompareNative()) {
        // `localeCompare`: two flat strings (`localeOrder`), the live registers saved.
        stringChars(RSI, RCX, bad);
        loadValue(name_[in.b + 2u], RDX);
        needString(RDX, bad);
        stringChars(RDX, RCX, bad);
        const std::vector<int> keep = ssaLiveRegs();
        ssaSaveRegs(keep);
        a_.mov(RDI, RSI);
        a_.mov(RSI, RDX);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmSsaCompareStrings));
        a_.callC(RAX);
        ssaRestoreRegs(keep);
        a_.aluI32(7, RAX, 2);
        a_.jcc(CE, bad);
    } else {
    {
        // A rope is joined here, not left for (a string built by `+` and then read through); a string kept as bytes is
        // widened.
        Label joined;
        a_.testI8(mem(RSI, kStrBits), StringCell::kRope | StringCell::kLatin1);
        a_.jcc(CE, joined);
        const std::vector<int> keep = ssaLiveRegs();
        ssaSaveRegs(keep);
        a_.mov(RDI, RSI);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmSsaFlatten));
        a_.callC(RAX);
        ssaRestoreRegs(keep);
        loadValue(name_[in.b + 1u], RSI);
        a_.bind(joined);
    }
    loadI32(name_[in.b + 2u], RDX, &bad);
    a_.mov32(RDX, RDX);
    a_.alu32(7, RDX, mem(RSI, kStrLength));
    a_.jcc(CAE, bad);  // also a negative index
    stringChars(RSI, RCX, bad);
    a_.movzx16(RAX, mem(RCX, RDX, 2));
    if (f->rare()->native == stringCodePointNative()) {
        // `codePointAt`: a lead surrogate with a trail one after it is the code point of the pair.
        Label done;
        a_.mov32(RDI, RAX);
        a_.aluI32(4, RDI, 0xFC00);
        a_.aluI32(7, RDI, 0xD800);
        a_.jcc(CNE, done);
        a_.mov32(RDI, RDX);
        a_.aluI32(0, RDI, 1);
        a_.alu32(7, RDI, mem(RSI, kStrLength));
        a_.jcc(CAE, done);
        a_.movzx16(RDI, mem(RCX, RDI, 2));
        a_.mov32(RDX, RDI);
        a_.aluI32(4, RDX, 0xFC00);
        a_.aluI32(7, RDX, 0xDC00);
        a_.jcc(CNE, done);
        a_.shiftI32(4, RAX, 10);
        a_.alu32(0, RAX, RDI);
        a_.aluI32(0, RAX, 0x10000 - 0xDC00 - (0xD800 << 10));
        a_.bind(done);
    }
    }
    if (sval_[ssa_->defBase[i]].rep == kRepI32) {
        ssaDefI32(i);
    } else {
        a_.or_(RAX, R14);
        ssaDef(i, kVInt | kVNotCell);
    }
}

/// `s.startsWith(k)` or `s.endsWith(k)` with one argument: the callee the built-in one on `String.prototype`.
JSFunction* Baseline::ssaStrTestCallee(std::uint32_t i)
{
    const Ins& in = code_->code[i];
    if (ssaOn_ < 2 || in.opcode() != Op::Call || in.c != 1 || (i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed)) ||
        !vm_.protos.string)
        return nullptr;
    for (std::uint32_t j = i; (j = writerBefore(j, in.b)) != ~0u;) {
        const Ins& r = code_->code[j];
        if (r.opcode() != Op::GetProp || r.a != in.b)
            return nullptr;
        std::uint8_t attrs = 0;
        JSValue* slot = vm_.protos.string->findOwn(vm_, code_->atoms[r.c], &attrs);
        if (!slot || (attrs & attr::kAccessor) || !isFunction(*slot))
            return nullptr;
        auto* f = static_cast<JSFunction*>(asObject(*slot));
        if (!(f->flags & JSFunction::kNative) || otherRealm(vm_, f) || !f->rare() || f->rare()->native != stringIndexOfNative())
            return nullptr;
        const auto how = reinterpret_cast<std::intptr_t>(f->rare()->nativeData);
        return how == 3 || how == 4 ? f : nullptr;
    }
    return nullptr;
}

/// The argument of `ssaStrTestCallee`'s call is a constant string of 1 to 8 units.
bool Baseline::ssaStrTestConst(std::uint32_t i)
{
    const std::uint32_t v = name_[code_->code[i].b + 2u];
    if (v == ssa::kNone || !sval_[v].isConst)
        return false;
    const JSValue k = JSValue::raw(sval_[v].bits);
    return isString(k) && asString(k)->length >= 1 && asString(k)->length <= 8 && !(asString(k)->bits & StringCell::kRope);
}

/// `s.startsWith(k)`, `s.endsWith(k)` of `ssaStrTestCallee` with a short constant `k`: the callee and a string checked, then
/// its units at the one place compared with `k`'s, a few at a time against immediates (a string kept as bytes against
/// `k`'s bytes, when it has them); a rope is joined first. Anything else leaves.
void Baseline::ssaStrTest(std::uint32_t i, JSFunction* f)
{
    const Ins& in = code_->code[i];
    holdValue(toJSValue(f));
    const bool ends = reinterpret_cast<std::intptr_t>(f->rare()->nativeData) == 4;
    const JSValue kv = JSValue::raw(sval_[name_[in.b + 2u]].bits);
    holdValue(kv);
    std::uint16_t units[8];
    const StringView kt = const_cast<StringCell*>(asString(kv))->text();
    const std::int32_t k = std::int32_t(kt.size());
    bool bytes = true;
    for (std::int32_t u = 0; u < k; ++u) {
        units[u] = std::uint16_t(kt[std::size_t(u)]);
        bytes = bytes && units[u] < 256;
    }
    Label& bad = ssaExit(i);
    if (!ssaCalleeKnown(name_[in.b], f)) {
        loadValue(name_[in.b], RAX);
        a_.movImm(RCX, toJSValue(f).bits);
        a_.cmp(RAX, RCX);
        a_.jcc(CNE, bad);
    }
    loadValue(name_[in.b + 1u], RSI);
    needStringV(name_[in.b + 1u], RSI, bad);
    // `n` bytes at [rcx + at], 8, 4, 2 and 1 at a time; a difference goes to `no`.
    auto compare = [&](std::int32_t at, const std::uint8_t* want, std::int32_t n, Label& no) {
        while (n > 0) {
            if (n >= 8) {
                std::uint64_t x;
                std::memcpy(&x, want, 8);
                a_.mov(RAX, mem(RCX, at));
                a_.movImm(RDX, x);
                a_.cmp(RAX, RDX);
                a_.jcc(CNE, no);
                at += 8, want += 8, n -= 8;
            } else if (n >= 4) {
                std::uint32_t x;
                std::memcpy(&x, want, 4);
                a_.cmpI32(mem(RCX, at), std::int32_t(x));
                a_.jcc(CNE, no);
                at += 4, want += 4, n -= 4;
            } else if (n >= 2) {
                std::uint16_t x;
                std::memcpy(&x, want, 2);
                a_.cmpI16(mem(RCX, at), x);
                a_.jcc(CNE, no);
                at += 2, want += 2, n -= 2;
            } else {
                a_.cmpI8(mem(RCX, at), *want);
                a_.jcc(CNE, no);
                at += 1, want += 1, n -= 1;
            }
        }
    };
    Label again, inl, wide, narrow, rope, no, done;
    a_.bind(again);
    a_.cmpI32(mem(RSI, kStrLength), k);
    a_.jcc(CB, no);
    a_.testI8(mem(RSI, kStrBits), StringCell::kOutOfLine);
    a_.jcc(CE, inl);
    a_.testI8(mem(RSI, kStrBits), StringCell::kRope);
    a_.jcc(CNE, rope);
    a_.mov(RCX, mem(RSI, kStrChars));
    a_.testI8(mem(RSI, kStrBits), StringCell::kLatin1);
    a_.jcc(CNE, narrow);
    a_.jmp(wide);
    a_.bind(inl);
    a_.lea(RCX, mem(RSI, kStrChars));
    a_.bind(wide);
    if (ends) {
        a_.mov32(RDX, mem(RSI, kStrLength));
        a_.lea(RCX, mem(RCX, RDX, 2));
    }
    compare(ends ? -2 * k : 0, reinterpret_cast<const std::uint8_t*>(units), 2 * k, no);
    a_.movImm(RAX, kTrue);
    a_.jmp(done);
    a_.bind(narrow);
    if (!bytes) {
        a_.jmp(no);  // a unit above 255 is in no string kept as bytes
    } else {
        std::uint8_t b8[8];
        for (std::int32_t u = 0; u < k; ++u)
            b8[u] = std::uint8_t(units[u]);
        if (ends) {
            a_.mov32(RDX, mem(RSI, kStrLength));
            a_.alu(0, RCX, RDX);
        }
        compare(ends ? -k : 0, b8, k, no);
        a_.movImm(RAX, kTrue);
        a_.jmp(done);
    }
    a_.bind(rope);
    {
        const std::vector<int> keep = ssaLiveRegs();
        ssaSaveRegs(keep);
        a_.mov(RDI, RSI);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmSsaFlatten));
        a_.callC(RAX);
        ssaRestoreRegs(keep);
        loadValue(name_[in.b + 1u], RSI);
        a_.jmp(again);
    }
    a_.bind(no);
    a_.movImm(RAX, kFalse);
    a_.bind(done);
    ssaDef(i, std::uint8_t(kVBool | kVNotCell));
}

/// `s.slice(a, b)` or `s.substring(a, b)` with two arguments: the callee the built-in one on `String.prototype`.
JSFunction* Baseline::ssaSubEqCallee(std::uint32_t i)
{
    const Ins& in = code_->code[i];
    if (ssaOn_ < 2 || in.opcode() != Op::Call || in.c != 2 || (i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed)) ||
        !vm_.protos.string)
        return nullptr;
    for (std::uint32_t j = i; (j = writerBefore(j, in.b)) != ~0u;) {
        const Ins& r = code_->code[j];
        if (r.opcode() != Op::GetProp || r.a != in.b)
            return nullptr;
        std::uint8_t attrs = 0;
        JSValue* slot = vm_.protos.string->findOwn(vm_, code_->atoms[r.c], &attrs);
        if (!slot || (attrs & attr::kAccessor) || !isFunction(*slot))
            return nullptr;
        auto* f = static_cast<JSFunction*>(asObject(*slot));
        if (!(f->flags & JSFunction::kNative) || otherRealm(vm_, f) || !f->rare() || f->rare()->native != stringSliceNative())
            return nullptr;
        const auto how = reinterpret_cast<std::intptr_t>(f->rare()->nativeData);
        return how == 0 || how == 1 ? f : nullptr;
    }
    return nullptr;
}

/// `s.slice(a, b) === k` (or `substring`, `!==`, a jump on either) of `subEqOf_`: the callee and a string checked, whole
/// numbers for `a` and `b` (else the call leaves), the range worked out as the built-in does, and its units compared with
/// `k`'s in place (a string kept as bytes against `k`'s bytes); a rope is joined first. No string is made: the call's
/// answer is whether they are equal, which only the compare reads.
void Baseline::ssaSubEq(std::uint32_t i, JSFunction* f)
{
    const Ins& in = code_->code[i];
    holdValue(toJSValue(f));
    const bool substring = reinterpret_cast<std::intptr_t>(f->rare()->nativeData) == 1;
    const JSValue kv = JSValue::raw(subEqK_[i]);
    holdValue(kv);
    std::uint16_t units[16];
    const StringView kt = const_cast<StringCell*>(asString(kv))->text();
    const std::int32_t k = std::int32_t(kt.size());
    bool bytes = true;
    for (std::int32_t u = 0; u < k; ++u) {
        units[u] = std::uint16_t(kt[std::size_t(u)]);
        bytes = bytes && units[u] < 256;
    }
    Label& bad = ssaExit(i);
    if (!ssaCalleeKnown(name_[in.b], f)) {
        loadValue(name_[in.b], RAX);
        a_.movImm(RCX, toJSValue(f).bits);
        a_.cmp(RAX, RCX);
        a_.jcc(CNE, bad);
    }
    loadValue(name_[in.b + 1u], RSI);
    needStringV(name_[in.b + 1u], RSI, bad);
    {
        // A rope is joined here (its units are read in place).
        Label flat;
        a_.testI8(mem(RSI, kStrBits), StringCell::kRope);
        a_.jcc(CE, flat);
        const std::vector<int> keep = ssaLiveRegs();
        ssaSaveRegs(keep);
        a_.mov(RDI, RSI);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmSsaFlatten));
        a_.callC(RAX);
        ssaRestoreRegs(keep);
        loadValue(name_[in.b + 1u], RSI);
        a_.bind(flat);
    }
    loadI32(name_[in.b + 2u], RDX, &bad);
    loadI32(name_[in.b + 3u], RDI, &bad);
    a_.mov32(RDX, RDX);
    a_.mov32(RDI, RDI);
    a_.mov32(RCX, mem(RSI, kStrLength));
    // The range, as `stringSlice` has it: [rdx, rdi).
    auto clamp = [&](Reg r) {
        a_.alu32(6, RAX, RAX);
        a_.test32(r, r);
        a_.cmov(CL, r, RAX);
        a_.alu32(7, r, RCX);
        a_.cmov(CG, r, RCX);
    };
    auto relative = [&](Reg r) {
        Label above, done;
        a_.test32(r, r);
        a_.jcc(CGE, above);
        a_.alu32(0, r, RCX);
        a_.alu32(6, RAX, RAX);
        a_.test32(r, r);
        a_.cmov(CL, r, RAX);
        a_.jmp(done);
        a_.bind(above);
        a_.alu32(7, r, RCX);
        a_.cmov(CG, r, RCX);
        a_.bind(done);
    };
    if (substring) {
        clamp(RDX);
        clamp(RDI);
        a_.mov(RAX, RDX);
        a_.alu32(7, RDX, RDI);
        a_.cmov(CG, RDX, RDI);
        a_.cmov(CG, RDI, RAX);
    } else {
        relative(RDX);
        relative(RDI);
    }
    Label no, done, inl, wide, narrow;
    // (An empty range, `b` before `a`, is no `k` of one unit or more.)
    a_.alu32(5, RDI, RDX);
    a_.aluI32(7, RDI, k);
    a_.jcc(CNE, no);
    // `n` bytes at [rcx], 8, 4, 2 and 1 at a time; a difference goes to `no`.
    auto compare = [&](const std::uint8_t* want, std::int32_t n) {
        std::int32_t at = 0;
        while (n > 0) {
            if (n >= 8) {
                std::uint64_t x;
                std::memcpy(&x, want, 8);
                a_.mov(RAX, mem(RCX, at));
                a_.movImm(RDI, x);
                a_.cmp(RAX, RDI);
                a_.jcc(CNE, no);
                at += 8, want += 8, n -= 8;
            } else if (n >= 4) {
                std::uint32_t x;
                std::memcpy(&x, want, 4);
                a_.cmpI32(mem(RCX, at), std::int32_t(x));
                a_.jcc(CNE, no);
                at += 4, want += 4, n -= 4;
            } else if (n >= 2) {
                std::uint16_t x;
                std::memcpy(&x, want, 2);
                a_.cmpI16(mem(RCX, at), x);
                a_.jcc(CNE, no);
                at += 2, want += 2, n -= 2;
            } else {
                a_.cmpI8(mem(RCX, at), *want);
                a_.jcc(CNE, no);
                at += 1, want += 1, n -= 1;
            }
        }
    };
    a_.testI8(mem(RSI, kStrBits), StringCell::kOutOfLine);
    a_.jcc(CE, inl);
    a_.mov(RCX, mem(RSI, kStrChars));
    a_.testI8(mem(RSI, kStrBits), StringCell::kLatin1);
    a_.jcc(CNE, narrow);
    a_.jmp(wide);
    a_.bind(inl);
    a_.lea(RCX, mem(RSI, kStrChars));
    a_.bind(wide);
    a_.lea(RCX, mem(RCX, RDX, 2));
    compare(reinterpret_cast<const std::uint8_t*>(units), 2 * k);
    a_.movImm(RAX, kTrue);
    a_.jmp(done);
    a_.bind(narrow);
    if (!bytes) {
        a_.jmp(no);  // a unit above 255 is in no string kept as bytes
    } else {
        std::uint8_t b8[16];
        for (std::int32_t u = 0; u < k; ++u)
            b8[u] = std::uint8_t(units[u]);
        a_.alu(0, RCX, RDX);
        compare(b8, k);
        a_.movImm(RAX, kTrue);
        a_.jmp(done);
    }
    a_.bind(no);
    a_.movImm(RAX, kFalse);
    a_.bind(done);
    ssaDef(i, std::uint8_t(kVBool | kVNotCell));
}

CodeBlock* Baseline::ssaDirectCallee(std::uint32_t i, bool arrays) const
{
    const Ins& in = code_->code[i];
    if (ssaOn_ < 2 || in.opcode() != Op::Call || i >= code_->callProf.size() || !code_->callProf[i] ||
        (code_->flags & CodeBlock::kBuiltin))
        return nullptr;
    CodeBlock* C = vm_.codeByUid(code_->callProf[i]);
    return C && (def_ || in.c <= C->nparams) && callsPlainly(C, in.c, arrays) ? C : nullptr;
}

/// Whether a call of `C` with `argc` arguments asks for a frame only (`arrays`: or for an array of few of them too).
bool Baseline::callsPlainly(const CodeBlock* C, std::uint32_t argc, bool arrays)
{
    return !(C->flags & (CodeBlock::kLazy | CodeBlock::kGenerator | CodeBlock::kAsync | CodeBlock::kAsyncGen | CodeBlock::kClassConstructor | CodeBlock::kProgram)) &&
           (!capturesArgs(C, argc) || (arrays && argc <= 16));
}

/// An element of an array literal: stored behind the last while the array of values has room (it was made with room for
/// the literal's elements). No room (a spread) or another kind of array leaves the code.
void Baseline::ssaArrayPush(std::uint32_t i)
{
    const Ins& in = code_->code[i];
    if (numberLiteralPush(*code_, i))
        return;  // (the array was made with it: `jitNewArrayFilled`)
    const std::uint32_t va = name_[in.a], vx = name_[in.b];
    Label& bad = ssaExit(i);
    loadValue(va, RAX);
    // An arguments object a function run in place makes for itself (`NewArray` with c 2, just before its pushes): of the
    // same layout, but not an array for what follows.
    bool args = false;
    for (std::uint32_t k = i, seen = 0; k-- > 0 && seen < 64; ++seen)
        if (code_->code[k].opcode() == Op::NewArray && code_->code[k].a == in.a) {
            args = code_->code[k].c == 2;
            break;
        }
    if (args && !known(va, kVArray)) {
        Label ok;
        needObjV(va, RAX, bad);
        a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Arguments));
        a_.jcc(CE, ok);
        a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Array));
        a_.jcc(CNE, bad);
        a_.bind(ok);
        ssaKnow(va, kVObj);
    } else if (!known(va, kVArray)) {
        needObjV(va, RAX, bad);
        a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Array));
        a_.jcc(CNE, bad);
        ssaKnow(va, std::uint8_t(kVObj | kVArray));
    }
    a_.mov32(RCX, mem(RAX, kArrayLength));
    a_.alu32(7, RCX, mem(RAX, kArrayCapacity));
    a_.jcc(CAE, bad);
    loadValue(vx, RDX);
    const bool number = known(vx, kVInt) || (!sval_[vx].isConst && sval_[vx].rep != kRepTagged) ||
                        (sval_[vx].isConst && JSValue::raw(sval_[vx].bits).isNumber());
    if (number) {
        packAt(RAX, RCX);
    } else if (mayBeCell(vx)) {
        Label isNumber, stored;
        a_.test(RDX, R14);
        a_.jcc(CNE, isNumber);
        retain(RDX);
        a_.jmp(stored);
        a_.bind(isNumber);
        packAt(RAX, RCX);
        a_.bind(stored);
    }
    a_.mov(RSI, mem(RAX, kArrayElems));
    a_.mov(mem(RSI, RCX, 8), RDX);
    a_.inc32(mem(RAX, kArrayLength));
}

/// `a instanceof F` done in place: `F` is a constant, a function (of the runtime's as well, none made by `bind`) whose
/// `prototype` is an object in its usual slot (that object is returned), it inherits no `Symbol.hasInstance` of the
/// program's (`VM::hasInstanceGained` moves the epoch) and no object has a proxy for a prototype (a first one moves it).
JSObject* Baseline::ssaInstanceProto(std::uint32_t i) const
{
    const Ins& in = code_->code[i];
    if (ssaOn_ < 2 || in.opcode() != Op::InstanceOf || vm_.proxyAsProto)
        return nullptr;
    const std::uint32_t vc = name_[in.c];
    if (vc == ssa::kNone || !sval_[vc].isConst || !isFunction(JSValue::raw(sval_[vc].bits)))
        return nullptr;
    auto* f = static_cast<JSFunction*>(asObject(JSValue::raw(sval_[vc].bits)));
    if ((f->flags & (JSFunction::kLazyProps | JSFunction::kBound)) || !vm_.prototypeAt2(f) || !isObject(*f->slotAt(2)))
        return nullptr;
    if (vm_.hasInstanceSeen && vm_.inheritsHasInstance(f))
        return nullptr;
    return asObject(*f->slotAt(2));
}

/// The walk up the prototypes of the left operand, by their shapes, to `want` or to the end. The function is checked to
/// be as it was found (its shape, so `prototype` is where it was, and that value); an operand that is a proxy or a
/// function leaves the code. With no `want` the function is read here: a constructor of the program with its properties
/// made, while nothing has a `Symbol.hasInstance` of the program's.
void Baseline::ssaInstanceOf(std::uint32_t i, JSObject* want)
{
    const Ins& in = code_->code[i];
    const std::uint32_t va = name_[in.b];
    ssaEpochCheck(i);
    Label& bad = ssaExit(i);
    if (want) {
        auto* f = static_cast<JSFunction*>(asObject(JSValue::raw(sval_[name_[in.c]].bits)));
        a_.movImm(RCX, reinterpret_cast<std::uint64_t>(f));
        a_.cmpI32(mem(RCX, 0), std::int32_t(f->h.shape));
        a_.jcc(CNE, bad);
        if (f->h.aux >= 3) {
            a_.mov(RDX, mem(RCX, kObjInline + 16));
        } else {
            a_.mov(RSI, mem(RCX, kObjSlots));
            a_.mov(RDX, mem(RSI, std::int32_t(8 * (2 - f->h.aux))));
        }
        a_.movImm(RSI, reinterpret_cast<std::uint64_t>(want));
        a_.cmp(RDX, RSI);
        a_.jcc(CNE, bad);
    } else {
        loadValue(name_[in.c], RCX);
        needObjV(name_[in.c], RCX, bad);
        a_.cmpI8(mem(RCX, kHdrCls), std::uint8_t(ObjClass::Function));
        a_.jcc(CNE, bad);
        a_.mov32(RDX, mem(RCX, kFnFlags));
        a_.aluI32(4, RDX, std::int32_t(JSFunction::kNative | JSFunction::kLazyProps | JSFunction::kConstructor | JSFunction::kBound));
        a_.aluI32(7, RDX, std::int32_t(JSFunction::kConstructor));
        a_.jcc(CNE, bad);
        prototypeSlot();
        needObject(RDX, bad);
    }
    const bool never = sval_[va].isConst ? !JSValue::raw(sval_[va].bits).isCell() : sval_[va].rep != kRepTagged || known(va, kVNotCell);
    if (never) {
        a_.movImm(RAX, kFalse);
        ssaDef(i, kVBool | kVNotCell);
        return;
    }
    Label no, walk, done;
    loadValue(va, RAX);
    if (!known(va, kVObj)) {
        a_.test(RAX, R15);
        a_.jcc(CNE, no);
        a_.cmpI8(mem(RAX, kHdrKind), kObjectKind);
        a_.jcc(CNE, no);
    }
    a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Proxy));
    a_.jcc(CE, bad);
    a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Function));
    a_.jcc(CE, bad);
    a_.movImm(RDI, reinterpret_cast<std::uint64_t>(vm_.shapeTable()));
    a_.bind(walk);
    a_.mov32(RSI, mem(RAX, 0));
    a_.aluI32(4, RSI, std::int32_t(kShapeIndexMask));
    a_.mov(RSI, mem(RDI, RSI, 8));
    a_.mov(RAX, mem(RSI, kShapeProto));
    a_.test(RAX, RAX);
    a_.jcc(CE, no);
    a_.cmp(RAX, RDX);
    a_.jcc(CNE, walk);
    a_.movImm(RAX, kTrue);
    a_.jmp(done);
    a_.bind(no);
    a_.movImm(RAX, kFalse);
    a_.bind(done);
    ssaDef(i, kVBool | kVNotCell);
}

/// `Call` of a function of code `C` (the frame written: the callee, `this` and the arguments in their slots), its frame
/// pushed from constants; anything else goes to `slow`, the baseline call sequence. Comes back after the instruction.
void Baseline::ssaDirectCall(std::uint32_t i, CodeBlock* C, Label& slow)
{
    const Ins& in = code_->code[i];
    const unsigned base = in.b, argc = in.c;
    throws_.emplace_back(i, Label{});
    Label& exc = throws_.back().second;
    // The register holds a function of that code (compared by uid: a block that died leaves no stale match).
    const std::uint32_t vf = name_[base];
    const JSValue kf = vf != ssa::kNone && sval_[vf].isConst ? JSValue::raw(sval_[vf].bits) : JSValue::undefined();
    if (isFunction(kf) && static_cast<JSFunction*>(asObject(kf))->code == C) {
        // A constant one, of that code as long as it has not been given other code to run.
        a_.movImm(RAX, kf.bits);
        a_.movImm(RCX, reinterpret_cast<std::uint64_t>(C));
        a_.cmp(RCX, mem(RAX, kFnCode));
        a_.jcc(CNE, slow);
    } else {
        a_.mov(RAX, R(base));
        needObject(RAX, slow);
        a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Function));
        a_.jcc(CNE, slow);
        a_.mov(RCX, mem(RAX, kFnCode));
        a_.test(RCX, RCX);
        a_.jcc(CE, slow);
        a_.movImm(RDX, C->uid);
        a_.cmp(RDX, mem(RCX, kCbUid));
        a_.jcc(CNE, slow);
    }
    a_.mov(RDX, mem(RCX, def_ ? kCbArgsEntry : kCbTier1));
    a_.test(RDX, RDX);
    a_.jcc(CE, slow);
    a_.movI8(mem(RCX, kCbAge), 0);
    // The callee's registers in rdi and its frame in rsi, as its code takes them. No register that holds a value of this
    // code is written before the arguments are read below (but r10, where the limits are checked here).
    a_.lea(RDI, R(base + 1));
    a_.lea(RSI, mem(R13, std::int32_t(sizeof(Frame))));
    if (!limitNeed_) {
        // The frame and one past it filled: the stack is never filled closer than 8 to its end (`VM::fillStack`).
        a_.lea(R10, mem(RDI, std::int32_t(8 * C->nregs + 8)));
        a_.alu(7, R10, mem(R12, kVmStackInit));
        a_.jcc(CA, slow);
        a_.alu(7, RSI, mem(R12, kVmFrameLimit));
        a_.jcc(CAE, slow);
        a_.alu(7, RSP, mem(R12, kVmStackFloor));
        a_.jcc(CB, slow);
    }
    // (The frame record is past the top until the top moves: written early, it frees rax and rcx.)
    a_.mov(mem(RSI, kFrameCode), RCX);
    a_.mov(mem(RSI, kFrameFn), RAX);
    if (Asm::kPatchesPoll && !*vm_.interruptSet && !mayMergeLater(code_, i, C->uid)) {
        // The host has no interrupt handler: the call counts nothing down (a load and a store of one word on each
        // call). When the host sets one, a jump out is written over the instruction that comes next
        // (`VM::interruptArmed`, as at a loop's back edge): the call is made by the interpreter, and this code makes
        // way for code that counts (exit kind 7).
        ssaExits_.push_back(SsaExit{i, name_, frame_, liveBefore_, Label{}});
        ssaExits_.back().kind = 7;
        if ((!epochSites_.empty() && epochSites_.back().first == a_.here()) ||
            (!pollSites_.empty() && pollSites_.back().first == a_.here()))
            a_.nop();  // (that instruction is another site's)
        pollSites_.emplace_back(a_.patchSite(), &ssaExits_.back().label);
    } else {
        a_.mov32(RAX, mem(R12, kVmTicks));
        a_.aluI32(5, RAX, 1);
        a_.jcc(CBE, slow);
        a_.mov32(mem(R12, kVmTicks), RAX);
    }
    // Caller registers the callee's frame covers past the arguments: a plain one is overwritten, a cell goes the long way.
    const unsigned window = code_->nregs > base + 1 ? code_->nregs - (base + 1) : 0;
    // (A deferred frame has nothing to let go of there. Past the callee's registers, a call it makes may reach them.)
    // (A deferred frame: the parameters there is no argument for. The callee's code sees to its other registers.)
    if (def_)
        for (unsigned r = 1 + argc; r <= C->nparams; ++r)
            a_.mov(mem(RDI, std::int32_t(8 * r)), std::int32_t(kUndefined));
    for (unsigned r = 1 + argc; !def_ && r < window; ++r) {
        const std::uint32_t at = frame_[base + 1 + r];
        if (at != ssa::kNone && sval_[at].isConst && sval_[at].bits == kUndefined)
            continue;  // as it is
        if (!def_ && !windowPlain(i, base + 1 + r)) {
            a_.mov(RAX, mem(RDI, std::int32_t(8 * r)));
            a_.test(RAX, R15);
            a_.jcc(CE, slow);
        }
        a_.mov(mem(RDI, std::int32_t(8 * r)), std::int32_t(kUndefined));
    }
    const std::uint32_t vt = name_[base + 1];
    const bool thisFixed = !(C->flags & (CodeBlock::kStrict | CodeBlock::kArrow | CodeBlock::kNoThis)) && !(vt != ssa::kNone && known(vt, kVObj));
    if (thisFixed) {
        // A sloppy function called with no `this` gets the global object; with a primitive one, the long way makes an
        // object of it.
        Label thisOk, someThis;
        a_.mov(RAX, R(base + 1));
        a_.aluI(4, RAX, -9);
        a_.cmpI(RAX, std::int32_t(kNull));
        a_.jcc(CNE, someThis);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(vm_.global));
        a_.mov(R(base + 1), RAX);
        a_.jmp(thisOk);
        a_.bind(someThis);
        a_.mov(RAX, R(base + 1));
        needObject(RAX, slow);
        a_.bind(thisOk);
    }
    a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&code_->code[i + 1]));
    a_.mov(mem(R13, kFramePc), RAX);
    static_assert(sizeof(Frame) == 64, "a frame is found by a shift");
    a_.lea(RAX, mem(RSI, std::int32_t(sizeof(Frame))));
    a_.mov(mem(R12, kVmFrameTop), RAX);
    a_.mov(mem(RSI, kFramePc), 0);
    a_.mov(mem(RSI, kFrameR), RDI);
    a_.movImm(RAX, (std::uint64_t(argc) << 32) | in.a);
    a_.mov(mem(RSI, kFrameRetDst), RAX);
    a_.mov(mem(RSI, kFrameEntry - 1), std::int32_t(0x100));
    bool reads = false;
    for (const Ins& ci : C->code)
        reads = reads || ci.opcode() == Op::NewTarget || ci.opcode() == Op::SetNewTarget || ci.opcode() == Op::SuperCall;
    if (reads) {
        a_.mov(mem(RSI, kFrameNewTarget), std::int32_t(kUndefined));
        a_.mov(mem(RSI, kFrameGen), std::int32_t(kUndefined));
    }
    if (def_) {
        // `this` and the first two arguments in registers too (`CodeBlock::argsEntry`): from where the values are, not
        // from the slots just written (a read of those would wait for the stores). A value with no place of its own is
        // in its frame slot only. The way in goes through r9: the second argument is read after that.
        auto placed = [&](std::uint32_t v, bool last) {
            if (v == ssa::kNone || sval_[v].isConst)
                return v != ssa::kNone;
            return hasLoc(v) && !(sval_[v].reg == R10 && !limitNeed_) && !(last && sval_[v].reg == R9);
        };
        if (!thisFixed && placed(vt, false))
            loadValue(vt, RAX);
        else
            a_.mov(RAX, R(base + 1));
        if (argc < 1)
            a_.movImm(RCX, kUndefined);
        else if (placed(name_[base + 2], false))
            loadValue(name_[base + 2], RCX);
        else
            a_.mov(RCX, R(base + 2));
        a_.mov(R9, RDX);
        if (argc < 2)
            a_.movImm(RDX, kUndefined);
        else if (placed(name_[base + 3], true))
            loadValue(name_[base + 3], RDX);
        else
            a_.mov(RDX, R(base + 3));
        a_.callReg(R9);
    } else {
        a_.mov(RDX, mem(RDX, kTierEntry));
        a_.callReg(RDX);
    }
    a_.test(RAX, RAX);
    a_.jcc(CE, exc);
    write(in.a, RAX);
}

/// The checks of `ssaDirectCall`'s stack limits, made once for every direct call of the code: the registers to
/// `limitNeed_` past `regs` (filled here when they are not yet: `VM::fillStack`), one more frame past `frame`, and the
/// native stack once it has gone `drop` bytes down. To `out` when one fails. Uses rax and rcx.
void Baseline::ssaEntryLimits(Reg regs, Reg frame, std::int32_t drop, Label& out)
{
    Label filled, fill;
    a_.lea(RAX, mem(regs, std::int32_t(8 * limitNeed_)));
    a_.alu(7, RAX, mem(R12, kVmStackInit));
    a_.jcc(CBE, filled);
    a_.alu(7, RAX, mem(R12, kVmStackFillLimit));
    a_.jcc(CA, out);
    a_.mov(RCX, mem(R12, kVmStackInit));
    a_.bind(fill);
    a_.mov(mem(RCX, 0), std::int32_t(kUndefined));
    a_.aluI(0, RCX, 8);
    a_.alu(7, RCX, RAX);
    a_.jcc(CB, fill);
    a_.mov(mem(R12, kVmStackInit), RCX);
    a_.bind(filled);
    a_.lea(RAX, mem(frame, std::int32_t(sizeof(Frame))));
    a_.alu(7, RAX, mem(R12, kVmFrameLimit));
    a_.jcc(CAE, out);
    a_.mov(RAX, mem(R12, kVmStackFloor));
    a_.aluI(0, RAX, drop);
    a_.alu(7, RSP, RAX);
    a_.jcc(CB, out);
}

bool Baseline::ssaArith(std::uint32_t i)
{
    const Ins& in = code_->code[i];
    Op op = in.opcode();
    const bool compare = op == Op::Lt || op == Op::Le || op == Op::Gt || op == Op::Ge;
    if (!compare && !intArith_[i])
        return false;
    const bool shift = op == Op::Shl || op == Op::Shr || op == Op::UShr;
    bool rr = op == Op::Add || op == Op::Sub || op == Op::Mul || op == Op::BitAnd || op == Op::BitOr ||
              op == Op::BitXor || op == Op::Mod || op == Op::Div || shift || compare;
    std::uint32_t va = name_[in.b];
    std::uint32_t vb = rr ? name_[in.c] : ssa::kNone;
    std::int32_t imm = op == Op::Inc ? 1 : op == Op::Dec ? -1 : std::int32_t(std::int16_t(in.c));
    const std::uint32_t def = ssa_->defBase[i];
    Label& bad = ssaExit(i);
    if (compare) {
        // Into a boolean: rax 0 or 1, then false or true.
        Label done;
        ssaRelation(i, va, vb, 0, false, bad, [&](Cond c, bool) {
            a_.setccZx(c, RAX);
            a_.jmp(done);
        });
        a_.bind(done);
        a_.aluI32(1, RAX, std::int32_t(kFalse));
        ssaDef(i, kVBool | kVNotCell);
        return true;
    }
    const bool bitwise = op == Op::BitAnd || op == Op::BitOr || op == Op::BitXor || op == Op::BitAndI ||
                         op == Op::BitOrI || op == Op::BitXorI || op == Op::ShlI || op == Op::ShrI || op == Op::UShrI ||
                         op == Op::BitNot || shift;
    // Made in the result's own register when it has one that holds no operand (an exit reads the operands), else in
    // rax; an int32 operand in a register is read where it is.
    auto regOf = [&](std::uint32_t v) {
        return v != ssa::kNone && !sval_[v].isConst && sval_[v].rep == kRepI32 && sval_[v].reg >= 0 ? sval_[v].reg : -1;
    };
    auto anyReg = [&](std::uint32_t v) { return v != ssa::kNone && !sval_[v].isConst ? sval_[v].reg : -1; };
    if (op == Op::Add || op == Op::Mul || op == Op::BitAnd || op == Op::BitOr || op == Op::BitXor) {
        // The order does not matter: a constant goes second, the operand whose register the result takes first.
        if (intConst(va) || (!intConst(vb) && sval_[def].rep == kRepI32 && regOf(vb) >= 0 && sval_[def].reg == regOf(vb) &&
                             anyReg(va) != regOf(vb)))
            std::swap(va, vb);
    }
    if (rr && intConst(vb) && op != Op::Div && (op != Op::Mod || JSValue::raw(sval_[vb].bits).asInt32() > 0)) {
        imm = JSValue::raw(sval_[vb].bits).asInt32();
        op = op == Op::Add      ? Op::AddI
             : op == Op::Sub    ? Op::SubI
             : op == Op::Mul    ? Op::MulI
             : op == Op::BitAnd ? Op::BitAndI
             : op == Op::BitOr  ? Op::BitOrI
             : op == Op::BitXor ? Op::BitXorI
             : op == Op::Mod    ? Op::ModI
             : op == Op::Shl    ? Op::ShlI
             : op == Op::Shr    ? Op::ShrI
                                : Op::UShrI;
        rr = false;
        vb = ssa::kNone;
    }
    const int rb = regOf(vb);
    // An operation that cannot fail once its operands are read (bitwise, or an add that may wrap) may also write over its
    // first operand's register, which no exit reads after it. (Not one that is converted there: the second may leave yet.)
    // (`noOvf_`: a step the loop's test keeps from overflowing.)
    const bool wraps = wrapOk_[def] != 0 || noOvf_[def] != 0;  // every use truncates, or it cannot: no overflow check
    const bool noFailAfter = (bitwise && regOf(va) >= 0 && op != Op::UShr && !(op == Op::UShrI && !(imm & 31))) ||
                             (wraps && (op == Op::Add || op == Op::Sub || op == Op::AddI ||
                                                          op == Op::SubI || op == Op::Inc || op == Op::Dec ||
                                                          op == Op::Mul || op == Op::MulI));
    // So may an add whose overflow puts the operand back on its way to the exit.
    const bool undo = !wraps && regOf(va) >= 0 && va != vb &&
                      (op == Op::AddI || op == Op::SubI || op == Op::Inc || op == Op::Dec ||
                       ((op == Op::Add || op == Op::Sub) && rb >= 0));
    // A difference that may wrap, made in its second operand's register (`a - b` as `-b + a`): nothing leaves after it.
    if (op == Op::Sub && rr && wraps && rb >= 0 && sval_[def].rep == kRepI32 && sval_[def].reg == rb && regOf(va) >= 0 &&
        regOf(va) != rb) {
        a_.neg32(Reg(rb));
        a_.alu32(0, Reg(rb), Reg(regOf(va)));
        name_[in.a] = def;
        return true;
    }
    Reg t = RAX;
    if (sval_[def].rep == kRepI32 && sval_[def].reg >= 0 && sval_[def].reg != anyReg(vb) &&
        (sval_[def].reg != anyReg(va) || noFailAfter || undo))
        t = Reg(sval_[def].reg);
    if (bitwise)  // ToInt32 of each operand: a double truncates
        loadToInt32(va, t, bad);
    else
        loadI32(va, t, &bad);
    Reg b = RCX;
    if (rr) {
        if (rb >= 0 && !shift)
            b = Reg(rb);
        else if (bitwise)
            loadToInt32(vb, RCX, bad);  // (a shift's count is in rcx)
        else
            loadI32(vb, RCX, &bad);
    }
    auto overflow = [&]() {
        if (wraps)
            return;
        if (regOf(va) != int(t)) {
            a_.jcc(CO, bad);
            return;
        }
        const bool minus = op == Op::SubI || op == Op::Sub;
        undos_.push_back(Undo{Label{}, &bad, minus, t, rr ? rb : -1, imm});
        a_.jcc(CO, undos_.back().label);
    };
    // `x | 0` and the like: the operand is the result.
    const bool identity = (imm == 0 && (op == Op::AddI || op == Op::SubI || op == Op::BitOrI || op == Op::BitXorI)) ||
                          ((imm & 31) == 0 && (op == Op::ShlI || op == Op::ShrI)) || (imm == -1 && op == Op::BitAndI);
    switch (identity ? Op::Nop : op) {
    case Op::Nop: break;
    case Op::AddI: case Op::Inc: case Op::Dec: a_.aluI32(0, t, imm); overflow(); break;
    case Op::SubI: a_.aluI32(5, t, imm); overflow(); break;
    case Op::BitAndI: a_.aluI32(4, t, imm); break;
    case Op::BitOrI: a_.aluI32(1, t, imm); break;
    case Op::BitXorI: a_.aluI32(6, t, imm); break;
    case Op::ShlI: a_.shiftI32(4, t, imm & 31); break;
    case Op::ShrI: a_.shiftI32(7, t, imm & 31); break;
    case Op::Add: a_.alu32(0, t, b); overflow(); break;
    case Op::Sub: a_.alu32(5, t, b); overflow(); break;
    case Op::BitAnd: a_.alu32(4, t, b); break;
    case Op::BitOr: a_.alu32(1, t, b); break;
    case Op::BitXor: a_.alu32(6, t, b); break;
    case Op::UShrI:
        a_.shiftI32(5, t, imm & 31);
        if ((imm & 31) == 0 && !nonNeg_[va]) {
            a_.test32(t, t);
            a_.jcc(CS, bad);
        }
        break;
    case Op::Shl: a_.shiftCl32(4, t); break;
    case Op::Shr: a_.shiftCl32(7, t); break;
    case Op::UShr:  // a result past int32 is a double
        a_.shiftCl32(5, t);
        a_.test32(t, t);
        a_.jcc(CS, bad);
        break;
    case Op::BitNot: a_.not32(t); break;
    case Op::Neg:
        // Zero is -0 then, and the least int32 has no opposite: the interpreter's.
        a_.test32(t, t);
        a_.jcc(CE, bad);
        a_.aluI32(7, t, INT32_MIN);
        a_.jcc(CE, bad);
        a_.neg32(t);
        break;
    case Op::Mod:
        if (!nonNeg_[va]) {
            a_.test32(t, t);
            a_.jcc(CS, bad);
        }
        a_.aluI32(7, b, 0);
        a_.jcc(CLE, bad);
        if (b != RCX)
            a_.mov32(RCX, b);
        a_.mov32(RAX, t);
        a_.cdq();
        a_.idiv32(RCX);
        a_.mov32(t, RDX);
        break;
    case Op::Div: {
        const std::int32_t by = intConst(vb) ? JSValue::raw(sval_[vb].bits).asInt32() : 0;
        if (by > 0 && (by & (by - 1)) == 0 && (!wraps || nonNeg_[va])) {
            if (by > 1 && !wraps) {
                a_.mov32(RDX, t);
                a_.aluI32(4, RDX, by - 1);
                a_.jcc(CNE, bad);
            }
            if (by > 1)
                a_.shiftI32(7, t, __builtin_ctz(unsigned(by)));
            break;
        }
        // A remainder, or a divisor that is not above zero (the result may be -0 or past int32): the interpreter's.
        if (!wraps) {
            a_.aluI32(7, b, 0);
            a_.jcc(CLE, bad);
        }
        if (b != RCX)
            a_.mov32(RCX, b);
        a_.mov32(RAX, t);
        a_.cdq();
        a_.idiv32(RCX);
        if (!wraps) {
            a_.test32(RDX, RDX);
            a_.jcc(CNE, bad);
        }
        a_.mov32(t, RAX);
        break;
    }
    case Op::ModI: {
        // A dividend below zero: the interpreter's (its remainder may be -0). A power of two is a mask.
        if (!nonNeg_[va]) {
            a_.test32(t, t);
            a_.jcc(CS, bad);
        }
        if ((imm & (imm - 1)) == 0) {
            a_.aluI32(4, t, imm - 1);
        } else {
            // x / d for 0 <= x < 2^31 as (x * M) >> (32 + l), M = floor(2^(32+l) / d) + 1, l = ceil(log2 d): no divide.
            const unsigned l = 32u - unsigned(__builtin_clz(std::uint32_t(imm - 1)));
            const std::uint64_t magic = (std::uint64_t(1) << (32 + l)) / std::uint64_t(imm) + 1;
            if (t != RAX) {
                a_.mov32(RAX, t);
                a_.movImm(RCX, magic);
                a_.mul64(RAX, RCX);
                a_.shiftI(5, RAX, int(32 + l));
                a_.imulI32(RCX, RAX, imm);
                a_.alu32(5, t, RCX);
            } else {
                a_.mov32(RDX, t);  // x, kept
                a_.mov32(RAX, RDX);  // (its high half may hold a tag)
                a_.movImm(RCX, magic);
                a_.mul64(RAX, RCX);
                a_.shiftI(5, RAX, int(32 + l));
                a_.imulI32(RCX, RAX, imm);
                a_.alu32(5, RDX, RCX);
                a_.mov32(t, RDX);
            }
        }
        break;
    }
    case Op::MulI: {
        if (wraps) {  // every use truncates, and the exact product is below 2^53: its low half is all that counts
            a_.imulI32(t, t, imm);
            break;
        }
        // An overflow, or a zero that may be a negative zero: the interpreter's.
        a_.imulI32(RDX, t, imm);
        a_.jcc(CO, bad);
        if (!(imm >= 0 && nonNeg_[va]) && !zeroOk_[def]) {
            Label nz;
            a_.test32(RDX, RDX);
            a_.jcc(CNE, nz);
            if (imm < 0) {
                a_.jmp(bad);
            } else {
                a_.test32(t, t);
                a_.jcc(CS, bad);
            }
            a_.bind(nz);
        }
        a_.mov32(t, RDX);
        break;
    }
    case Op::Mul: {
        if (wraps) {
            a_.mulWrap32(t, b);
            break;
        }
        // An overflow, or a zero that may be a negative zero (an operand below zero): the interpreter's.
        // Two not below zero: no -0. (`zeroOk_`: no use tells it from zero.)
        const bool noNegZero = (nonNeg_[va] && vb != ssa::kNone && nonNeg_[vb]) || zeroOk_[def];
        if (!noNegZero)
            a_.mov32(RDX, t);
        a_.imul32(t, b);
        a_.jcc(CO, bad);
        if (!noNegZero) {
            Label nz;
            a_.test32(t, t);
            a_.jcc(CNE, nz);
            a_.alu32(1, RDX, b);
            a_.jcc(CS, bad);
            a_.bind(nz);
        }
        break;
    }
    default:
        break;
    }
    if (t != RAX) {
        name_[in.a] = def;
        return true;
    }
    ssaDefI32(i);
    return true;
}

/// Arithmetic on numbers where the site has made doubles (and maybe int32s), nothing else: in xmm0.
bool Baseline::ssaArithF64(std::uint32_t i)
{
    const Ins& in = code_->code[i];
    const Op op = in.opcode();
    const bool rr = op == Op::Add || op == Op::Sub || op == Op::Mul || op == Op::Div;
    Label& bad = ssaExit(i);
    if (op == Op::Mod || op == Op::ModI) {
        // Two int32s, the first not below zero and the second above it: the integer remainder. Else that of the two
        // numbers. Anything that is no number leaves.
        const std::uint32_t def = ssa_->defBase[i];
        const std::uint32_t va = name_[in.b], vb = op == Op::Mod ? name_[in.c] : ssa::kNone;
        const std::int32_t imm = std::int32_t(std::int16_t(in.c));
        const int x = sval_[def].reg >= 0 && sval_[def].rep == kRepF64 ? sval_[def].reg : 0;
        Label slow, call, done;
        auto intIn = [&](std::uint32_t v, Reg r) {
            const SVal& sv = sval_[v];
            if (sv.isConst ? !JSValue::raw(sv.bits).isInt32() : sv.rep == kRepF64)
                return false;
            if (sv.isConst || sv.rep == kRepI32) {
                loadI32(v, r, nullptr);
            } else {
                loadValue(v, r);
                a_.cmp(r, R14);
                a_.jcc(CB, slow);
            }
            return true;
        };
        if (op == Op::ModI)
            a_.movImm(RCX, std::uint32_t(imm));
        if ((op == Op::ModI || intIn(vb, RCX)) && intIn(va, RAX)) {
            if (op == Op::Mod) {
                a_.aluI32(7, RCX, 0);
                a_.jcc(CLE, slow);
            }
            a_.aluI32(7, RAX, 0);
            a_.jcc(CL, slow);
            a_.cdq();
            a_.idiv32(RCX);
            a_.cvtsi2sd32(x, RDX);
            a_.jmp(done);
        }
        a_.bind(slow);
        loadF64(va, 0, &bad);
        if (op == Op::ModI) {
            a_.movImm(RCX, std::uint32_t(imm));
            a_.cvtsi2sd32(1, RCX);
        } else {
            loadF64(vb, 1, &bad);
        }
        if (Asm::kModInline) {
            a_.modsd(call);
            if (x != 0)
                a_.movaps(x, 0);
            a_.jmp(done);
            a_.bind(call);
        }
        const std::vector<int> keep = ssaLiveRegs();
        ssaSaveRegs(keep);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(static_cast<double (*)(double, double)>(&std::fmod)));
        a_.callC(RAX);
        ssaRestoreRegs(keep);
        if (x != 0)
            a_.movaps(x, 0);
        a_.bind(done);
        ssaDefF64(i, x);
        return true;
    }
    if (op == Op::UShrI) {
        // `x >>> 0`: ToInt32 of the operand, read as unsigned.
        const std::uint32_t def = ssa_->defBase[i];
        const int x = sval_[def].reg >= 0 && sval_[def].rep == kRepF64 ? sval_[def].reg : 0;
        loadToInt32(name_[in.b], RAX, bad);
        a_.mov32(RAX, RAX);
        a_.cvtsi2sd64(x, RAX);
        ssaDefF64(i, x, true);
        return true;
    }
    if (op == Op::Exp) {
        ssaPower(name_[in.b], name_[in.c], bad);
        ssaDefF64(i, 0);
        return true;
    }
    if (op == Op::Neg) {
        const std::uint32_t def = ssa_->defBase[i];
        const int x = sval_[def].reg >= 0 && sval_[def].rep == kRepF64 ? sval_[def].reg : 0;
        loadF64(name_[in.b], 1, &bad);
        a_.movImm(RDX, std::uint64_t(1) << 63);
        a_.movqToX(x, RDX);
        a_.xorps(x, 1);
        ssaDefF64(i, x, kTameEitherSign && tameIn(name_[in.b]));
        return true;
    }
    // In the result's own register when it has one that is not the second operand's; the second operand where it is.
    const std::uint32_t def = ssa_->defBase[i];
    const std::uint32_t vb = rr ? name_[in.c] : ssa::kNone;
    if (hasAvx()) {
        // Three operands: `d = a op b` in one instruction, each operand in the register it is in (a boxed number the
        // loop keeps unboxed, `ssaLoopNums_`, in that one) and the result in its own.
        auto regOf = [&](std::uint32_t v) {
            if (v == ssa::kNone || sval_[v].isConst)
                return -1;
            return sval_[v].rep == kRepF64 ? int(sval_[v].reg) : sval_[v].rep == kRepTagged ? numRegOf(v) : -1;
        };
        const std::uint32_t va = name_[in.b];
        const bool tame = tameIn(va) && tameIn(vb);
        int ra = regOf(va), rb = rr ? regOf(vb) : -1;
        if (rb < 0) {
            if (rr) {
                loadF64(vb, 1, &bad);
            } else {
                a_.movImm(RDX, std::uint32_t(std::int32_t(std::int16_t(in.c))));
                a_.cvtsi2sd32(1, RDX);
            }
            rb = 1;
        }
        if (ra < 0) {
            loadF64(va, 0, &bad);
            ra = 0;
        }
        const int xd = sval_[def].rep == kRepF64 && sval_[def].reg >= 0 ? sval_[def].reg : 0;
        a_.vsd(op == Op::Add || op == Op::AddI ? 0x58 : op == Op::Sub || op == Op::SubI ? 0x5C : op == Op::Mul || op == Op::MulI ? 0x59 : 0x5E,
               xd, ra, rb);
        ssaDefF64(i, xd, tame);
        return true;
    }
    const bool inReg = rr && !sval_[vb].isConst && sval_[vb].rep == kRepF64 && sval_[vb].reg >= 0;
    int y = inReg ? sval_[vb].reg : 1;
    int x = sval_[def].reg >= 0 && sval_[def].rep == kRepF64 && sval_[def].reg != y ? sval_[def].reg : 0;
    if (inReg && x == 0 && sval_[def].rep == kRepF64 && sval_[def].reg == y &&
        (op == Op::Add || op == Op::Mul)) {
        // The result takes the second operand's register: the order does not matter, so do it there, with no move.
        const std::uint32_t va = name_[in.b];
        const bool aReg = !sval_[va].isConst && sval_[va].rep == kRepF64 && sval_[va].reg >= 0;
        const int z = aReg ? sval_[va].reg : 1;
        if (!aReg)
            loadF64(va, 1, &bad);
        if (op == Op::Add)
            a_.addsd(y, z);
        else
            a_.mulsd(y, z);
        ssaDefF64(i, y, tameIn(va) && tameIn(vb));
        return true;
    }
    if (rr && !inReg)
        loadF64(vb, 1, &bad);
    // A sum, difference, product or quotient of tame doubles is tame: an operand that is a NaN comes out as it went
    // in, and an invalid operation makes the processor's own NaN (on arm64 the canonical one).
    const bool tame = tameIn(name_[in.b]) && tameIn(vb);
    loadF64(name_[in.b], x, &bad);
    if (!rr) {
        a_.movImm(RDX, std::uint32_t(std::int32_t(std::int16_t(in.c))));
        a_.cvtsi2sd32(1, RDX);
    }
    switch (op) {
    case Op::Add: case Op::AddI: a_.addsd(x, y); break;
    case Op::Sub: case Op::SubI: a_.subsd(x, y); break;
    case Op::Mul: case Op::MulI: a_.mulsd(x, y); break;
    default: a_.divsd(x, y); break;
    }
    ssaDefF64(i, x, tame);
    return true;
}

bool Baseline::ssaPutFast(std::uint32_t i) const
{
    if (i + 1 >= n_ || code_->code[i + 1].opcode() != Op::Cache)
        return false;
    const std::uint16_t cacheId = code_->code[i + 1].a;
    if (cacheId == kNoCache || (i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed)))
        return false;
    const InlineCache& ic = code_->caches[cacheId];
    if (ic.shape == 0 || ic.next != 0 || ic.holder || (ic.flags & InlineCache::kMegaSite))
        return false;
    // More shapes (`PolyCache`): each a write to an own data property.
    if (ic.pad) {
        if (ic.pad > code_->poly.size())
            return false;
        const PolyCache& pc = code_->poly[ic.pad - 1];
        for (std::uint8_t k = 0; k < pc.n; ++k)
            if (pc.e[k].kind != PolyEntry::Write)
                return false;
    }
    return true;
}

bool Baseline::ssaGlobalFast(std::uint32_t i) const
{
    const Ins& in = code_->code[i];
    if (i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed) && code_->tier2Tries >= 2)
        return false;
    std::uint8_t attrs = 0;
    const JSValue* slot = vm_.globalVar(*code_, code_->atoms[in.b], &attrs);
    return slot && !(attrs & attr::kAccessor);
}

/// Whether instruction `i` is done in place (no template, no step: nothing it does clobbers a register), as the code
/// generator will decide it knowing at least what is known now. Called with `name_` and `vKnown_` as they are before it.
bool Baseline::ssaNative(std::uint32_t i)
{
    const Ins& in = code_->code[i];
    const Op op = in.opcode();
    switch (op) {
    case Op::Nop: case Op::Mov: case Op::LoadUndef: case Op::LoadNull: case Op::LoadTrue: case Op::LoadFalse:
    case Op::LoadHole: case Op::LoadUninit: case Op::LoadInt: case Op::LoadK: case Op::Jmp: case Op::Ret:
        return true;
    default:
        break;
    }
    if (ssaOn_ < 2)
        return false;
    if (elim_[i])
        return true;
    const bool failed = i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed);
    auto plainConst = [&](std::uint32_t v) {
        if (!sval_[v].isConst)
            return false;
        const JSValue k = JSValue::raw(sval_[v].bits);
        return !k.isNumber() && !k.isCell();
    };
    auto equalsNative = [&](std::uint32_t va, std::uint32_t vb, bool loose) {
        const bool pa = plainConst(va), pb = plainConst(vb);
        if (loose && (pa || pb))
            return JSValue::raw(sval_[pa ? va : vb].bits).isNullish();
        if (pa || pb || (known(va, kVInt) && known(vb, kVInt)) || !loose)
            return true;
        return !failed;
    };
    switch (op) {
    case Op::GetProp: return !ssaReadEntries(i).empty() || ssaLengthSite(i) || ssaStringProtoIndex(i) >= 0 || ssaColdRead(i);
    case Op::New: return !ssaNewArrayPlan(i).isUndefined() || ssaNewPlan(i, nullptr);
    case Op::NewObject: case Op::NewBox: case Op::Closure: {
        // A literal never made (`ssaPlanVirtual`), a function or its box (`ssaPlanVirtualClosures`), runs nothing.
        const std::uint32_t d = ssa_->defBase[i];
        return d < virt_.size() && virt_[d];
    }
    case Op::NewThis: return ssaNewPlan(i, nullptr);
    case Op::Call:
        return mathOf_[i] != nullptr || viewOf_[i] != nullptr || pushOf_[i] != nullptr || ssaCharCodeCallee(i) != nullptr || leafOf_[i] != nullptr ||
               (i < subEqOf_.size() && subEqOf_[i] != 0) ||
               (ssaStrTestCallee(i) != nullptr && ssaStrTestConst(i));
    case Op::PutProp: {
        // Under several shapes only a number is stored in place: a value that may be a cell needs every live value
        // owned first, which costs more than the template there (splay was 1.5% slower).
        const std::uint32_t x = name_[in.c];
        const bool number = x != ssa::kNone && !mayBeCell(x) &&
                            (sval_[x].rep != kRepTagged || (sval_[x].isConst && JSValue::raw(sval_[x].bits).isNumber()));
        const bool several = i + 1 < n_ && code_->code[i + 1].opcode() == Op::Cache && code_->code[i + 1].a != kNoCache &&
                             code_->caches[code_->code[i + 1].a].pad != 0;
        return (ssaPutFast(i) && (!several || number)) || ssaAddFast(i);
    }
    case Op::InitProp: return ssaAddFast(i);
    case Op::GetGlobal: return sval_[ssa_->defBase[i]].isConst || ssaGlobalFast(i);
    case Op::InstanceOf: return !failed && ssaOn_ >= 2 && !vm_.proxyAsProto && (!vm_.hasInstanceSeen || ssaInstanceProto(i));
    case Op::ArrayPush: return !failed;
    case Op::GetUpval: case Op::GetBox: case Op::PutUpval: case Op::PutBox: case Op::FnBox: case Op::ProxyPart:
        return true;
    case Op::TrapResult:
        return !failed;
    case Op::CheckInit: case Op::CheckObject:
        return !failed;
    case Op::In:  // (an element of an array, `ssaIn`)
        return !failed;
    case Op::ToNumeric: case Op::Not: case Op::TypeOf:
        return !failed;
    case Op::GetElem: case Op::PutElem: {
        if (op == Op::GetElem && (ssaPrivateSite(i) || ssaStringSite(i)))
            return !failed;
        ElemKind kind;
        return ssaElemPlan(i, op == Op::PutElem, &kind) != 0;
    }
    case Op::Eq: case Op::Ne: case Op::StrictEq: case Op::StrictNe:
        return equalsNative(name_[in.b], name_[in.c], op == Op::Eq || op == Op::Ne);
    case Op::AddI: case Op::SubI: case Op::Inc: case Op::Dec: case Op::BitAndI: case Op::BitOrI: case Op::BitXorI:
    case Op::ShlI: case Op::ShrI: case Op::Add: case Op::Sub: case Op::Mul: case Op::BitAnd: case Op::BitOr:
    case Op::BitXor: case Op::Div: case Op::MulI: case Op::Mod: case Op::Neg: case Op::BitNot: case Op::Shl: case Op::Shr:
    case Op::UShr: case Op::UShrI: case Op::Exp:
        return intArith_[i] || dblArith_[i];
    case Op::ModI:  // a positive divisor only
        return intArith_[i] && std::int16_t(in.c) > 0;
    case Op::Lt: case Op::Le: case Op::Gt: case Op::Ge:
        return !failed;
    case Op::JNullish: case Op::JNotNullish: case Op::JUndefined: case Op::JNotUndefined: case Op::JHole:
    case Op::JNotCode: case Op::JNotCallee: case Op::JNotArrayIter: case Op::JNotRest: case Op::JNotScriptFn: case Op::JNotPlainIter: case Op::JNotPromise: case Op::JNotBuiltin: case Op::JNotArgs: case Op::JNotGetter: case Op::JNotSetter:
        return true;
    case Op::ForInHas:
        return !failed;
    case Op::JNotGen: case Op::JNotPairs: case Op::IterPair: case Op::JNotAwaited: case Op::AwaitVal: case Op::AsyncEnter: case Op::AsyncLeave:
        return true;
    case Op::AsyncRet:
        return code_->code[i].c == 1;
    case Op::GenAt: case Op::GenGet: case Op::GenPut: case Op::GenRun: case Op::GenStop: case Op::GenRaw: case Op::GenEnd: case Op::GenFn:
        return true;
    case Op::GenStart: case Op::Yield: case Op::Await: case Op::YieldDelegate:
        return false;  // (whatever runs before the generator goes on may change anything)
    case Op::IterInit:
        return failed ? tableLayout().ok && i < code_->elemProf.size() && code_->elemProf[i] == elemprof::kTableIter
                      : ssaArrayIterPristine();
    case Op::IterNext:
        // (A site that has met other iterators steps them by the baseline code, which calls a generator's step.)
        return !failed || (i < code_->elemProf.size() && code_->elemProf[i] == elemprof::kTableIter);
    case Op::IterClose:
        return !failed;
    case Op::JTrue: case Op::JFalse:
        return known(name_[in.a], kVBool) || !failed;
    case Op::JStrictEq: case Op::JStrictNe: case Op::JEq: case Op::JNe:
        return equalsNative(name_[in.a], name_[in.b], op == Op::JEq || op == Op::JNe);
    case Op::JStrictEqI: case Op::JStrictNeI:
        return !failed || known(name_[in.a], kVInt);
    case Op::JLt: case Op::JLe: case Op::JGt: case Op::JGe: case Op::JNotLt: case Op::JNotLe: case Op::JNotGt:
    case Op::JNotGe:
        return !failed || (known(name_[in.a], kVInt) && known(name_[in.b], kVInt));
    case Op::JLtI: case Op::JLeI: case Op::JGtI: case Op::JGeI: case Op::JNotLtI: case Op::JNotLeI: case Op::JNotGtI:
    case Op::JNotGeI:
        return !failed || known(name_[in.a], kVInt);
    default:
        return false;
    }
}

/// Before code: each value's representation, which instructions are done in place, and where each value lives (a
/// register for its whole life when nothing between its definition and its last use clobbers registers, else a slot).
bool Baseline::ssaPlan(const std::vector<std::vector<ssa::Bits>>& liveAfter)
{
    const ssa::Graph& g = *ssa_;
    const std::uint32_t nb = std::uint32_t(g.blocks.size());
    const std::uint32_t nv = std::uint32_t(g.values.size());
    native_.assign(n_, 0);
    promBox_ = ssa::kNone;
    intArith_.assign(n_, 0);
    dblArith_.assign(n_, 0);
    // An arithmetic site that has failed: the function's int32 profiles are not to be trusted (doubles came after them),
    // and each site failing in turn would cost an exit and a compile. Its other adds and products are then decided by
    // their operands (`byOperands` below), as sites with an empty profile are.
    bool arithFailed = false;
    for (std::uint32_t i = 0; i < n_; i = opt::nextOf(*code_, i)) {
        const Op op = code_->code[i].opcode();
        if ((op == Op::Add || op == Op::Sub || op == Op::Mul || op == Op::AddI || op == Op::SubI || op == Op::MulI) &&
            i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed))
            arithFailed = true;
    }
    for (std::uint32_t i = 0; i < n_; i = opt::nextOf(*code_, i)) {
        const Op op = code_->code[i].opcode();
        const std::uint8_t prof = i < code_->prof.size() ? code_->prof[i] : 0;
        // A remainder of numbers that has made a double (`n % 0`), or whose int32 code has left: the integer
        // remainder where it is one, else that of doubles (`ssaArithF64`). Not once that code has left too (`kProfNoSpec`).
        if (ssaOn_ >= 2 && (op == Op::Mod || (op == Op::ModI && std::int16_t(code_->code[i].c) > 0)) && (prof & 3) && !(prof & 8) && !(prof & opt::kProfNoSpec) &&
            ((prof & 2) || (prof & opt::kProfFailed))) {
            dblArith_[i] = 1;
            continue;
        }
        if (ssaOn_ < 2 || (prof & opt::kProfFailed))
            continue;
        if (arithFailed && prof == 1 && (op == Op::Add || op == Op::Sub || op == Op::Mul || op == Op::MulI))
            continue;
        switch (op) {
        case Op::AddI: case Op::SubI: case Op::Inc: case Op::Dec: case Op::BitAndI: case Op::BitOrI: case Op::BitXorI:
        case Op::ShlI: case Op::ShrI: case Op::MulI: case Op::Add: case Op::Sub: case Op::Mul: case Op::BitAnd:
        case Op::BitOr: case Op::BitXor: case Op::ModI: case Op::Mod: case Op::Neg: case Op::BitNot: case Op::Shl:
        case Op::Shr: case Op::UShr: case Op::UShrI: case Op::Div:
            // A bitwise operation with nothing noted (0: the interpreter has not run it; the baseline code notes
            // nothing): its result is an int32 whatever the operands (a double truncates). A template there would make
            // every value across it live in a slot, in the hot code around it too.
            if (prof == 1 || (prof == 0 && (op == Op::BitAndI || op == Op::BitOrI || op == Op::BitXorI || op == Op::ShlI ||
                                            op == Op::ShrI || op == Op::BitAnd || op == Op::BitOr || op == Op::BitXor ||
                                            op == Op::BitNot || op == Op::Shl || op == Op::Shr ||
                                            (op == Op::UShrI && (code_->code[i].c & 31)))))
                intArith_[i] = 1;
            break;
        case Op::Exp:
            dblArith_[i] = 1;
            break;
        default:
            break;
        }
        switch (op) {
        case Op::Add: case Op::Sub: case Op::Mul: case Op::Div: case Op::AddI: case Op::SubI: case Op::MulI: case Op::Neg:
            if ((prof & 2) && !(prof & 8))
                dblArith_[i] = 1;
            break;
        case Op::UShrI:
            // `x >>> 0` that has made numbers past int32: the unsigned 32-bit value, as a double.
            if (!(code_->code[i].c & 31) && (prof & 2) && !(prof & 8))
                dblArith_[i] = 1;
            break;
        default:
            break;
        }
    }
    // An element read of a typed array makes a number of its kind.
    std::vector<std::uint8_t> elemRep(n_, 3);
    for (std::uint32_t i = 0; i < n_; i = opt::nextOf(*code_, i)) {
        ElemKind kind;
        if (code_->code[i].opcode() == Op::GenAt)
            elemRep[i] = 1;
        if (code_->code[i].opcode() != Op::GetElem)
            continue;
        const int plan = ssaElemPlan(i, false, &kind);
        const std::uint8_t prof = i < code_->prof.size() ? code_->prof[i] : 0;
        if (plan == 2)
            elemRep[i] = kind == ElemKind::Float64 || kind == ElemKind::Float32 || kind == ElemKind::Uint32 ? 2 : 1;
        else if (plan == 1 && prof && !(prof & ~3))
            elemRep[i] = prof == 1 && !(ssaElemKinds(i) & elemprof::kNumArray) ? 1 : 2;  // a plain array the site found numbers in, only
        else if (plan == 1 && !prof && ssaElemKinds(i) == elemprof::kNumArray)
            elemRep[i] = 2;  // (tier 1 notes the kind of array, not what it read)
        else if (plan == 1 && !prof && ssaElemKinds(i) == elemprof::kIntArray)
            elemRep[i] = 1;
    }
    // The kind a value that is a base of typed elements has (the first place that says decides); calls of `Math`.
    mathOf_.assign(n_, nullptr);
    viewOf_.assign(n_, nullptr);
    pushOf_.assign(n_, nullptr);
    leafOf_.assign(n_, nullptr);
    for (std::uint32_t b = 1; b < nb; ++b) {
        const ssa::Block& bl = g.blocks[b];
        if (!bl.reached)
            continue;
        std::vector<std::uint32_t> names = bl.nameIn;
        for (std::uint32_t i = bl.start; i < bl.end; i = opt::nextOf(*code_, i)) {
            const Ins& in = code_->code[i];
            const Op op = in.opcode();
            ElemKind kind;
            if ((op == Op::GetElem || op == Op::PutElem) && ssaElemPlan(i, op == Op::PutElem, &kind) == 2) {
                const std::uint32_t v = names[op == Op::GetElem ? in.b : in.a];
                if (v != ssa::kNone && typedKind_[v] == 0xFF)
                    typedKind_[v] = std::uint8_t(kind);
            }
            if (op == Op::Call) {
                mathOf_[i] = ssaMathCallee(i, names[in.b]);
                viewOf_[i] = mathOf_[i] ? nullptr : ssaViewCallee(i);
                pushOf_[i] = mathOf_[i] || viewOf_[i] ? nullptr : ssaArrayCallee(i);
                leafOf_[i] = mathOf_[i] || viewOf_[i] || pushOf_[i] ? nullptr : ssaLeafCallee(i, names[in.b]);
            }
            if (op == Op::Mov) {
                names[in.a] = names[in.b];
                continue;
            }
            const opt::Effects& e = ssa_->eff[i];
            for (std::size_t w = 0; w < e.wr.size(); ++w)
                names[e.wr[w]] = g.defBase[i] + std::uint32_t(w);
        }
    }
    // `s.slice(a, b) === "k"` and its kin: a call whose answer only the strict compare right after it reads (past a
    // `LoadK` of the constant), the call's register dead after the compare.
    subEqOf_.assign(n_, 0);
    subEqBy_.assign(n_, 0);
    subEqK_.assign(n_, 0);
    for (std::uint32_t b = 1; b < nb && ssaOn_ >= 2; ++b) {
        const ssa::Block& bl = g.blocks[b];
        if (!bl.reached || liveAfter[b].empty())
            continue;
        std::vector<std::uint32_t> at;
        for (std::uint32_t i = bl.start; i < bl.end; i = opt::nextOf(*code_, i))
            at.push_back(i);
        std::vector<std::uint32_t> names = bl.nameIn;
        for (std::size_t k = 0; k < at.size(); ++k) {
            const std::uint32_t i = at[k];
            const Ins& in = code_->code[i];
            if (in.opcode() == Op::Call && in.c == 2 && !mathOf_[i] && !viewOf_[i] && !pushOf_[i] && !leafOf_[i] && ssaSubEqCallee(i)) {
                std::size_t kj = k + 1;
                std::uint16_t kreg = 0xFFFF;
                std::uint32_t kname = ssa::kNone;
                if (kj < at.size() && code_->code[at[kj]].opcode() == Op::LoadK && code_->code[at[kj]].a != in.a) {
                    kreg = code_->code[at[kj]].a;
                    kname = g.defBase[at[kj]];
                    ++kj;
                }
                if (kj < at.size() && kj < liveAfter[b].size()) {
                    const std::uint32_t j = at[kj];
                    const Ins& c = code_->code[j];
                    const Op cop = c.opcode();
                    const bool jump = cop == Op::JStrictEq || cop == Op::JStrictNe;
                    const std::uint16_t x = jump ? c.a : c.b, y = jump ? c.b : c.c;
                    if ((jump || cop == Op::StrictEq || cop == Op::StrictNe) && (x == in.a) != (y == in.a)) {
                        const std::uint16_t other = x == in.a ? y : x;
                        const std::uint32_t kv = other == kreg ? kname : names[other];
                        const JSValue kval = kv != ssa::kNone && sval_[kv].isConst ? JSValue::raw(sval_[kv].bits) : JSValue::undefined();
                        const bool shortText = isString(kval) && !(asString(kval)->bits & StringCell::kRope) &&
                                               asString(kval)->length >= 1 && asString(kval)->length <= 16;
                        const bool dead = (!jump && c.a == in.a) || !ssa::bitTest(liveAfter[b][kj], in.a);
                        if (shortText && dead && !subEqBy_[j]) {
                            subEqOf_[i] = j + 1;
                            subEqBy_[j] = i + 1;
                            subEqK_[i] = kval.bits;
                        }
                    }
                }
            }
            if (in.opcode() == Op::Mov) {
                names[in.a] = names[in.b];
                continue;
            }
            const opt::Effects& e = ssa_->eff[i];
            for (std::size_t w = 0; w < e.wr.size(); ++w)
                names[e.wr[w]] = g.defBase[i] + std::uint32_t(w);
        }
    }
    // Arithmetic that nothing has noted (an empty profile: the interpreter never ran it, and the baseline code notes
    // nothing): what its operands are decides, below. All int32: int32 arithmetic, an exit on overflow; a double and
    // numbers: double arithmetic; anything else: the template.
    std::vector<std::vector<std::uint32_t>> operandsOf(nv);
    std::vector<std::uint8_t> byOperands(nv, 0);  // 1: an empty profile; 2: an int32 profile (a double operand widens it)
    std::vector<std::pair<std::uint32_t, std::uint32_t>> elemReads;  // (instruction, base value) of int32 array reads
    std::vector<std::uint8_t> baseMadeDoubles(nv, 0);
    if (ssaOn_ >= 2)
        for (std::uint32_t b = 1; b < nb; ++b) {
            const ssa::Block& bl = g.blocks[b];
            if (!bl.reached)
                continue;
            std::vector<std::uint32_t> names = bl.nameIn;
            for (std::uint32_t i = bl.start; i < bl.end; i = opt::nextOf(*code_, i)) {
                const Ins& in = code_->code[i];
                const Op op = in.opcode();
                const opt::Effects& e = ssa_->eff[i];
                const bool arith = op == Op::Add || op == Op::Sub || op == Op::Mul || op == Op::AddI || op == Op::SubI ||
                                   op == Op::MulI || op == Op::Inc || op == Op::Dec || op == Op::ModI || op == Op::Mod ||
                                   op == Op::Neg || op == Op::Div;
                if (op == Op::GetElem && names[in.b] != ssa::kNone) {
                    const std::uint8_t pe = i < code_->prof.size() ? code_->prof[i] : 0;
                    // (Of a plain array only: a typed array's read makes what its kind makes, whatever another read
                    // of the same value found; a place that met arrays and typed arrays may share its base with one.)
                    ElemKind ek;
                    if (elemRep[i] == 1 && ssaElemPlan(i, false, &ek) == 1)
                        elemReads.emplace_back(i, names[in.b]);
                    else if ((pe & 2) && !(pe & ~3))
                        baseMadeDoubles[names[in.b]] = 1;
                }
                const std::uint8_t pf = i < code_->prof.size() ? code_->prof[i] : 0;
                const bool distrusted = arithFailed && pf == 1 &&
                                        (op == Op::Add || op == Op::Sub || op == Op::Mul || op == Op::MulI);
                if (op == Op::ToNumeric && ssaOn_ >= 2 && g.defBase[i] != ssa::kNone && names[in.b] != ssa::kNone) {
                    // The number it is given: the same representation (`x++` of an int32 stays one).
                    const std::uint32_t d = g.defBase[i];
                    byOperands[d] = 1;
                    operandsOf[d].push_back(names[in.b]);
                } else if (arith && (pf == 0 || distrusted) && g.defBase[i] != ssa::kNone && !intArith_[i] && !dblArith_[i]) {
                    const std::uint32_t d = g.defBase[i];
                    byOperands[d] = 1;
                    for (std::uint16_t r : e.rd)
                        operandsOf[d].push_back(names[r]);
                } else if (arith && intArith_[i] && g.defBase[i] != ssa::kNone && op != Op::Inc && op != Op::Dec) {
                    // Profiled int32: a double among its operands (an element read that has made doubles since) makes it
                    // double arithmetic, which an int32 operand takes too; else each such site leaves in turn.
                    const std::uint32_t d = g.defBase[i];
                    byOperands[d] = 2;
                    for (std::uint16_t r : e.rd)
                        operandsOf[d].push_back(names[r]);
                }
                if (op == Op::Mov) {
                    names[in.a] = names[in.b];
                    continue;
                }
                for (std::size_t w = 0; w < e.wr.size(); ++w)
                    names[e.wr[w]] = g.defBase[i] + std::uint32_t(w);
            }
        }
    // A read of an array another read has found doubles in: a double too (each site learning it in turn would leave).
    for (const auto& [i, base] : elemReads)
        if (baseMadeDoubles[base])
            elemRep[i] = 2;
    // A box a loop may keep in a register (`promBox_`) is read there as a double.
    boxF64_.assign(n_, 0);
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    static const bool noBoxF64 = std::getenv("SSA_NOPROMBOX") != nullptr;
#else
    constexpr bool noBoxF64 = false;
#endif
    for (std::uint32_t h = 1; h < nb && !noBoxF64; ++h) {
        const std::uint32_t box = ssaPromCandidate(g, h);
        if (box == ssa::kNone)
            continue;
        for (std::uint32_t i = g.blocks[h].start; i < g.blocks[h].loopEnd; i = opt::nextOf(*code_, i))
            if (code_->code[i].opcode() == Op::GetBox && ssaValueBefore(i, code_->code[i].b) == box && g.defBase[i] != ssa::kNone &&
                !(i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed)))
                boxF64_[i] = 1;
        break;
    }
    // Representations: an instruction's by what it does; a phi's the least that holds every input.
    std::vector<std::uint8_t> cls(nv, 0);  // 0 none yet, 1 int32, 2 double, 3 boxed
    for (std::uint32_t v = 0; v < nv; ++v) {
        const ssa::Value& sv = g.values[v];
        if (sval_[v].isConst) {
            const JSValue k = JSValue::raw(sval_[v].bits);
            cls[v] = k.isInt32() ? 1 : k.isDouble() ? 2 : 3;
        } else if (byOperands[v] == 1) {
            cls[v] = 0;
        } else if (sv.kind == ssa::Value::Def) {
            cls[v] = intArith_[sv.at] ? 1 : dblArith_[sv.at] ? 2 : elemRep[sv.at];
            if (boxF64_[sv.at])
                cls[v] = 2;
            if (ssaOn_ >= 2 && cls[v] == 3 && (ssaLengthSite(sv.at) || ssaCharCodeCallee(sv.at)))
                cls[v] = 1;  // an int32 when it does not leave
            else if (cls[v] == 3 && (ssaSpecLoad(sv.at) || ssaSpecCall(sv.at))) {
                const std::uint8_t p = code_->prof[sv.at] & 11;
                cls[v] = p == 1 ? 1 : 2;  // what the load has made: int32s only, or numbers
            }
            if (JSFunction* f = viewOf_[sv.at]; f && (f->rare()->native == typedArraySetNative() || ssaTablePut(sv.at) || ssaPromiseSite(sv.at))) {
                cls[v] = 3;  // undefined, or the table, or whether it had the key, or a promise
            } else if (f) {
                const auto bits = reinterpret_cast<std::intptr_t>(f->rare()->nativeData);
                const ElemKind k = ElemKind(bits & 255);
                const std::uint8_t p = sv.at < code_->prof.size() ? code_->prof[sv.at] : 0;
                cls[v] = (bits & 256) ? 3 : k == ElemKind::Float32 || k == ElemKind::Float64 || k == ElemKind::Uint32 ? 3 : p == 1 || p == 0 ? 1 : 3;
            }
            if (const Context::NumberEntry* entry = leafOf_[sv.at] ? host::numberEntry(leafOf_[sv.at]) : nullptr) {
                const std::uint8_t p = sv.at < code_->prof.size() ? code_->prof[sv.at] : 0;
                cls[v] = entry->result == Context::NumberEntry::Int32                                             ? 1
                         : (entry->result == Context::NumberEntry::Float || entry->result == Context::NumberEntry::Double) && (p & 2) && !(p & ~3) ? 2
                                                                                                                                 : 3;
            }
            if (leafOf_[sv.at] && leafOf_[sv.at]->rare()->native == mathPowNative()) {
                const std::uint8_t p = sv.at < code_->prof.size() ? code_->prof[sv.at] : 0;
                cls[v] = p == 1 ? 1 : (p & 2) && !(p & ~3) ? 2 : 3;
            }
            if (JSFunction* f = mathOf_[sv.at]) {
                // A double only where results are seldom integers: a boxed double that is one would make int32 sites leave.
                const std::uint8_t p = sv.at < code_->prof.size() ? code_->prof[sv.at] : 0;
                const MathOp m = mathOp(f->rare()->native, f->rare()->nativeData);
                cls[v] = p == 1 || m == MathOp::Imul || m == MathOp::Clz32                                                       ? 1
                         : (p & 2) && !(p & ~3) && (m == MathOp::Sqrt || m == MathOp::Fround || m == MathOp::Unary) ? 2
                                                                                                    : 3;
            }
        } else if (sv.kind == ssa::Value::Entry) {
            cls[v] = 3;
        }
    }
    // A loop head whose instruction has not failed may check what comes in from before the loop (`loopGuards_`).
    auto guarded = [&](std::uint32_t b) {
        const ssa::Block& bl = g.blocks[b];
        return ssaOn_ >= 2 && bl.loopHeader && !(bl.start < code_->prof.size() && (code_->prof[bl.start] & opt::kProfFailed));
    };
    // Whether forward input `in` of a phi can be checked to be an int32 on its way in (a boxed value that is not a constant).
    auto checkable = [&](std::uint32_t in) { return !sval_[in].isConst && (cls[in] == 0 || cls[in] == 1 || cls[in] == 3); };
    auto doubleOp = [](const Ins& in) {
        const Op op = in.opcode();
        return op == Op::Mod || (op == Op::ModI && std::int16_t(in.c) > 0) || op == Op::Add || op == Op::Sub || op == Op::Mul || op == Op::AddI || op == Op::SubI || op == Op::MulI || op == Op::Neg ||
               op == Op::Div || op == Op::ToNumeric;
    };
    for (bool changed = true; changed;) {
        changed = false;
        for (std::uint32_t v = 0; v < nv; ++v) {
            if (!byOperands[v])
                continue;
            std::uint8_t m = 0;
            for (std::uint32_t o : operandsOf[v]) {
                std::uint8_t oc = o == ssa::kNone ? std::uint8_t(3) : cls[o];
                if (byOperands[v] == 2 && oc != 2)
                    oc = 1;  // profiled int32: a boxed operand is taken as the profile says
                m = std::max(m, oc);
            }
            std::uint8_t c = std::max(cls[v], m);
            // Doubles only where the double path has the operation (not `Inc`, `Dec`): else the template.
            if (c == 2 && !doubleOp(code_->code[g.values[v].at]))
                c = 3;
            if (c != cls[v]) {
                cls[v] = c;
                changed = true;
            }
        }
        for (std::uint32_t b = 1; b < nb; ++b)
            for (std::uint32_t p : g.blocks[b].phis) {
                const ssa::Value& pv = g.values[p];
                std::uint8_t c = cls[p], back = 0;
                bool check = guarded(b);
                for (std::size_t k = 0; k < pv.in.size(); ++k) {
                    const std::uint32_t in = pv.in[k];
                    if (in == p)
                        continue;
                    if (g.blocks[b].preds[k] >= b)
                        back = std::max(back, cls[in]);
                    else
                        check = check && checkable(in);
                }
                // A loop's int32 that comes in boxed: an int32 phi, the input checked on its way in.
                // (Not one that was a double before: what comes in may have been one then, and be anything by now.)
                if (check && back == 1 && c != 2)
                    c = std::max(c, back);
                else
                    for (std::uint32_t in : pv.in)
                        if (in != p)
                            c = std::max(c, cls[in]);
                if (c != cls[p]) {
                    cls[p] = c;
                    changed = true;
                }
            }
    }
    for (std::uint32_t v = 0; v < nv; ++v)
        if (byOperands[v]) {
            const std::uint32_t at = g.values[v].at;
            intArith_[at] = cls[v] == 1 || cls[v] == 0;
            dblArith_[at] = cls[v] == 2;
            if (cls[v] == 0)
                cls[v] = 1;
        }
    loopGuards_.assign(nb, {});
    epochLoops_.clear();
    kindLoops_.clear();
    getterKnown_.assign(n_, 0);
    for (std::uint32_t b = 1; b < nb; ++b) {
        if (!g.blocks[b].reached || !guarded(b))
            continue;
        const ssa::Block& bl = g.blocks[b];
        for (std::uint32_t p : bl.phis) {
            if (cls[p] != 1)
                continue;
            for (std::size_t k = 0; k < bl.preds.size(); ++k)
                if (bl.preds[k] < b && g.values[p].in[k] != p && cls[g.values[p].in[k]] != 1) {
                    loopGuards_[b].ints.push_back(p);
                    break;
                }
        }
        // A parameter the loop reads and does not write, whose profile has seen int32s only: checked once (a loop bound).
        for (unsigned r = 1; r <= code_->nparams && r < code_->nregs; ++r) {
            const std::uint32_t v = bl.nameIn[r];
            const std::size_t pp = n_ + (r - 1);
            if (v == r && !ssa::bitTest(g.loopWrites[b], r) && ssa::bitTest(bl.liveIn, r) && pp < code_->prof.size() &&
                code_->prof[pp] == 1 && sval_[v].rep == kRepTagged)
                loopGuards_[b].intParams.push_back(v);
        }
        // Element reads and writes in place, of a value the loop does not write: its kind checked once.
        for (std::uint32_t i = bl.start; i < bl.loopEnd; i = opt::nextOf(*code_, i)) {
            const Op op = code_->code[i].opcode();
            if (op != Op::GetElem && op != Op::PutElem)
                continue;
            ElemKind kind;
            const int plan = ssaElemPlan(i, op == Op::PutElem, &kind);
            const unsigned r = op == Op::GetElem ? code_->code[i].b : code_->code[i].a;
            const std::uint32_t v = bl.nameIn[r];
            if (!plan || plan >= 3 || v == ssa::kNone || ssa::bitTest(g.loopWrites[b], r) || sval_[v].isConst ||
                (plan == 1 && (ssaElemKinds(i) != elemprof::kArray || ssaElemMixed(i))))
                continue;
            std::vector<std::uint32_t>& list = plan == 1 ? loopGuards_[b].arrays : loopGuards_[b].typed;
            if (std::find(list.begin(), list.end(), v) == list.end())
                list.push_back(v);
        }
    }
    for (std::uint32_t v = 0; v < nv; ++v) {
        if (sval_[v].isConst)
            continue;
        sval_[v].rep = cls[v] == 1 ? kRepI32 : cls[v] == 2 ? kRepF64 : kRepTagged;
        if (sval_[v].rep == kRepI32)
            vDef_[v] = kVInt | kVNotCell;
        else if (sval_[v].rep == kRepF64)
            vDef_[v] = kVNotCell;
    }
    vKnown_ = vDef_;
    // An int32 add or subtract whose every use truncates to int32 (a bitwise operation, or another such add) needs no
    // overflow check: ToInt32 of the exact sum is the wrapped one. A product counts while its exact value stays below 2^53 (the ranges below).
    {
        auto isWrapOp = [](Op op) {
            return op == Op::Add || op == Op::Sub || op == Op::AddI || op == Op::SubI || op == Op::Inc || op == Op::Dec ||
                   op == Op::Mul || op == Op::MulI;
        };
        auto truncates = [](Op op) {
            switch (op) {
            case Op::BitAnd: case Op::BitOr: case Op::BitXor: case Op::Shl: case Op::Shr: case Op::UShr: case Op::BitAndI:
            case Op::BitOrI: case Op::BitXorI: case Op::ShlI: case Op::ShrI: case Op::UShrI:
                return true;
            default:
                return false;
            }
        };
        auto isInt = [&](std::uint32_t v) {
            return v != ssa::kNone && (sval_[v].isConst ? JSValue::raw(sval_[v].bits).isInt32() : sval_[v].rep == kRepI32);
        };
        // The exact value each int32 value can have (what the language computes, before any wrapping): constants, masks and
        // shifts bound it; sums and products of bounded values are bounded. A wrapped sum or product is right only while the
        // exact one is (below 2^53).
        constexpr double kI32Lo = -2147483648.0, kI32Hi = 2147483647.0, kExact = 9007199254740992.0;
        std::vector<std::pair<double, double>> range(nv, {kI32Lo, kI32Hi});
        // A sum or difference made in doubles (its place has made a number past int32) whose operands are int32s, or
        // such sums: a candidate for a wrapped int32 add, when every use truncates (`(a + b + c) | 0`).
        std::vector<std::uint8_t> cand(nv, 0);
        std::vector<std::pair<std::uint32_t, std::uint32_t>> candOps(nv, {ssa::kNone, ssa::kNone});
        // A value that is a whole number (or NaN) also where the baseline code makes it, after an exit.
        std::vector<std::uint8_t> whole(nv, 0);
        {
            auto rangeOf = [&](std::uint32_t v) -> std::pair<double, double> {
                if (v == ssa::kNone)
                    return {kI32Lo, kI32Hi};
                if (sval_[v].isConst) {
                    const JSValue k = JSValue::raw(sval_[v].bits);
                    if (k.isInt32())
                        return {double(k.asInt32()), double(k.asInt32())};
                }
                return range[v];
            };
            auto clampI32 = [&](std::pair<double, double> r) {
                // What ToInt32 makes of it: itself when it fits, else anything.
                return r.first >= kI32Lo && r.second <= kI32Hi ? r : std::pair<double, double>{kI32Lo, kI32Hi};
            };
            for (std::uint32_t b = 1; b < nb; ++b) {
                const ssa::Block& bl = g.blocks[b];
                if (!bl.reached)
                    continue;
                std::vector<std::uint32_t> names = bl.nameIn;
                for (std::uint32_t i = bl.start; i < bl.end; i = opt::nextOf(*code_, i)) {
                    const Ins& in = code_->code[i];
                    const Op op = in.opcode();
                    if (op == Op::Mov) {
                        names[in.a] = names[in.b];
                        continue;
                    }
                    const opt::Effects& e = ssa_->eff[i];
                    const std::uint32_t d = g.defBase[i];
                    if (d != ssa::kNone && e.wr.size() == 1 && !sval_[d].isConst && sval_[d].rep == kRepF64 && dblArith_[i] &&
                        (op == Op::Add || op == Op::Sub || op == Op::AddI || op == Op::SubI || op == Op::Mul || op == Op::MulI)) {
                        // (A product too: its range below says whether it is exact, `h * 31 + c | 0`.)
                        const bool two = op == Op::Add || op == Op::Sub || op == Op::Mul;
                        auto intish = [&](std::uint32_t v) { return isInt(v) || (v != ssa::kNone && cand[v]); };
                        if (intish(names[in.b]) && (!two || intish(names[in.c]))) {
                            cand[d] = 1;
                            candOps[d] = {names[in.b], two ? names[in.c] : ssa::kNone};
                        }
                    }
                    if (d != ssa::kNone && e.wr.size() == 1) {
                        const auto isWhole = [&](std::uint32_t v) { return v != ssa::kNone && (whole[v] || (sval_[v].isConst && isInt(v))); };
                        ElemKind kind;
                        if (truncates(op) || op == Op::LoadInt)
                            whole[d] = 1;
                        else if (isWrapOp(op))
                            whole[d] = isWhole(names[in.b]) && ((op != Op::Add && op != Op::Sub && op != Op::Mul) || isWhole(names[in.c]));
                        else if (op == Op::GetElem)
                            whole[d] = ssaElemPlan(i, false, &kind) == 2 && kind != ElemKind::Float32 && kind != ElemKind::Float64;
                        else
                            whole[d] = ssaCharCodeCallee(i) != nullptr;
                    }
                    if (d != ssa::kNone && e.wr.size() == 1 && !sval_[d].isConst && (sval_[d].rep == kRepI32 || cand[d])) {
                        const std::int32_t imm = op == Op::LoadInt ? std::int32_t(in.imm()) : std::int32_t(std::int16_t(in.c));
                        auto two = [&](auto f) {
                            const auto x = rangeOf(names[in.b]), y = rangeOf(names[in.c]);
                            return f(x, y);
                        };
                        auto mul = [](std::pair<double, double> x, std::pair<double, double> y) {
                            const double c[4] = {x.first * y.first, x.first * y.second, x.second * y.first, x.second * y.second};
                            return std::pair<double, double>{std::min(std::min(c[0], c[1]), std::min(c[2], c[3])),
                                                             std::max(std::max(c[0], c[1]), std::max(c[2], c[3]))};
                        };
                        std::pair<double, double> r{kI32Lo, kI32Hi};
                        switch (op) {
                        case Op::LoadInt: r = {double(imm), double(imm)}; break;
                        case Op::BitAndI:
                            if (imm >= 0)
                                r = {0, double(imm)};
                            break;
                        case Op::BitAnd: {
                            const auto x = clampI32(rangeOf(names[in.b])), y = clampI32(rangeOf(names[in.c]));
                            if (x.first >= 0 || y.first >= 0)
                                r = {0, std::min(x.first >= 0 ? x.second : kI32Hi, y.first >= 0 ? y.second : kI32Hi)};
                            break;
                        }
                        case Op::ShrI: {
                            const auto x = clampI32(rangeOf(names[in.b]));
                            const int k = imm & 31;
                            r = {std::floor(x.first / double(1u << k)), std::floor(x.second / double(1u << k))};
                            break;
                        }
                        case Op::UShrI:
                            if ((imm & 31) != 0)
                                r = {0, double(0xFFFFFFFFu >> (imm & 31))};
                            break;
                        case Op::AddI: case Op::Inc: case Op::Dec: {
                            const auto x = rangeOf(names[in.b]);
                            const double k = op == Op::Inc ? 1 : op == Op::Dec ? -1 : double(imm);
                            r = {x.first + k, x.second + k};
                            break;
                        }
                        case Op::SubI: {
                            const auto x = rangeOf(names[in.b]);
                            r = {x.first - imm, x.second - imm};
                            break;
                        }
                        case Op::Add: r = two([](auto x, auto y) { return std::pair<double, double>{x.first + y.first, x.second + y.second}; }); break;
                        case Op::Sub: r = two([](auto x, auto y) { return std::pair<double, double>{x.first - y.second, x.second - y.first}; }); break;
                        case Op::Mul: r = two(mul); break;
                        case Op::MulI: r = mul(rangeOf(names[in.b]), {double(imm), double(imm)}); break;
                        case Op::ModI:
                            // A remainder is below its divisor, and has the dividend's sign.
                            if (imm != 0 && imm != -2147483647 - 1) {
                                const double m = double(imm < 0 ? -imm : imm) - 1;
                                r = {rangeOf(names[in.b]).first >= 0 ? 0 : -m, m};
                            }
                            break;
                        case Op::GetElem: {
                            ElemKind kind;
                            if (ssaElemPlan(i, false, &kind) == 2)
                                switch (kind) {
                                case ElemKind::Int8: r = {-128, 127}; break;
                                case ElemKind::Uint8: case ElemKind::Uint8Clamped: r = {0, 255}; break;
                                case ElemKind::Int16: r = {-32768, 32767}; break;
                                case ElemKind::Uint16: r = {0, 65535}; break;
                                default: break;
                                }
                            break;
                        }
                        default: break;
                        }
                        range[d] = r;
                    }
                    for (std::size_t w = 0; w < e.wr.size(); ++w)
                        names[e.wr[w]] = d + std::uint32_t(w);
                }
            }
        }
        wrapOk_.assign(nv, 0);
        std::vector<std::uint8_t> badUse(nv, 0);
        std::vector<std::uint8_t> zeroBad(nv, 0);  // a use that tells a negative zero from zero
        std::vector<std::vector<std::uint32_t>> wrapUsers(nv);  // candidate defs that use the value
        for (std::uint32_t v = 0; v < nv; ++v) {
            const ssa::Value& sv = g.values[v];
            if (sv.kind == ssa::Value::Def && !sval_[v].isConst && sval_[v].rep == kRepI32 && intArith_[sv.at] &&
                isWrapOp(code_->code[sv.at].opcode()) && range[v].first > -kExact && range[v].second < kExact)
                wrapOk_[v] = 1;
            if (cand[v] && range[v].first > -kExact && range[v].second < kExact)
                wrapOk_[v] = 1;
            ElemKind kind;
            if (sv.kind == ssa::Value::Def && !sval_[v].isConst && sval_[v].rep == kRepF64 && code_->code[sv.at].opcode() == Op::GetElem &&
                ssaElemPlan(sv.at, false, &kind) == 2 && kind == ElemKind::Uint32)
                wrapOk_[v] = 1;  // an int32 then: what ToInt32 makes of the element
            if (sv.kind == ssa::Value::Phi)
                for (std::uint32_t in : sv.in)
                    if (in != ssa::kNone)
                        badUse[in] = zeroBad[in] = 1;
        }
        // Whether `v` may wrap although a sum takes it with `o`: an exit between the two hands on the wrapped `v`, and the baseline
        // code makes the sum. That is right modulo 2^32 for a whole number only: `o` is one always, or is made and tested before `v`.
        auto goesWith = [&](std::uint32_t o, std::uint32_t v) {
            if (o == ssa::kNone)
                return false;
            if (o == v || whole[o] || (sval_[o].isConst && isInt(o)))
                return true;
            const ssa::Value &a = g.values[o], &z = g.values[v];
            if (!isInt(o) || z.kind != ssa::Value::Def)
                return false;
            const std::uint32_t b = g.blockOf[z.at];
            if (a.kind == ssa::Value::Def && g.blockOf[a.at] == b)
                return a.at < z.at;
            const std::vector<std::uint32_t>& in = g.blocks[b].nameIn;  // (the block's own phis too)
            return std::find(in.begin(), in.end(), o) != in.end();
        };
        auto isProduct = [&](std::uint32_t v) {
            return v == ssa::kNone || (g.values[v].kind == ssa::Value::Def && (code_->code[g.values[v].at].opcode() == Op::Mul ||
                                                                              code_->code[g.values[v].at].opcode() == Op::MulI));
        };
        for (std::uint32_t b = 1; b < nb; ++b) {
            const ssa::Block& bl = g.blocks[b];
            if (!bl.reached)
                continue;
            std::vector<std::uint32_t> names = bl.nameIn;
            for (std::uint32_t i = bl.start; i < bl.end; i = opt::nextOf(*code_, i)) {
                const Ins& in = code_->code[i];
                const opt::Effects& e = ssa_->eff[i];
                const Op op = in.opcode();
                // The value a store into an integer typed array takes is truncated by the store.
                ElemKind kind = ElemKind::Float64;
                const bool intStore = op == Op::PutElem && ssaElemPlan(i, true, &kind) == 2 && kind != ElemKind::Float32 &&
                                      kind != ElemKind::Float64;
                if (op == Op::Div && Asm::hasToInt32() && (intArith_[i] || dblArith_[i]) && sval_[g.defBase[i]].rep != kRepTagged &&
                    isInt(names[in.b]) && isInt(names[in.c]))
                    wrapOk_[g.defBase[i]] = 1;  // the integer quotient then (with zero for a division by zero)
                for (std::uint16_t r : e.rd) {
                    const std::uint32_t v = names[r];
                    if (v == ssa::kNone)
                        continue;
                    if (truncates(op) || (intStore && r == in.c && in.a != in.c && in.b != in.c))
                        continue;
                    // A zero that should be a negative zero is the same to: an int32 sum with a constant, or with a value
                    // that is no such zero itself; an int32 difference it is taken from; a relation.
                    const bool sum = intArith_[i] &&
                                     (op == Op::AddI || op == Op::SubI || op == Op::Inc || op == Op::Dec ||
                                      (op == Op::Add && in.b != in.c && !isProduct(names[r == in.b ? in.c : in.b])) ||
                                      (op == Op::Sub && r == in.c && in.b != in.c));
                    const bool relation = (op >= Op::JLt && op <= Op::JNotGe) || (op >= Op::JLtI && op <= Op::JNotGeI) || op == Op::Lt || op == Op::Le || op == Op::Gt ||
                                          op == Op::Ge;
                    if (!sum && !relation)
                        zeroBad[v] = 1;
                    if (isWrapOp(op) && g.defBase[i] != ssa::kNone && wrapOk_[g.defBase[i]] &&
                        ((op != Op::Add && op != Op::Sub && op != Op::Mul) || goesWith(names[r == in.b ? in.c : in.b], v)))
                        wrapUsers[v].push_back(g.defBase[i]);
                    else
                        badUse[v] = 1;
                }
                for (std::uint16_t r : g.held(i))
                    if (names[r] != ssa::kNone)
                        badUse[names[r]] = zeroBad[names[r]] = 1;  // the handler's uses are not seen here
                if (op == Op::Mov) {
                    names[in.a] = names[in.b];
                    continue;
                }
                for (std::size_t w = 0; w < e.wr.size(); ++w)
                    names[e.wr[w]] = g.defBase[i] + std::uint32_t(w);
            }
        }
        zeroOk_.assign(nv, 0);
        for (std::uint32_t v = 0; v < nv; ++v) {
            if (badUse[v])
                wrapOk_[v] = 0;
            zeroOk_[v] = !zeroBad[v] && !sval_[v].isConst && sval_[v].rep == kRepI32 && g.values[v].kind == ssa::Value::Def &&
                         isProduct(v) && intArith_[g.values[v].at];
        }
        for (bool changed = true; changed;) {
            changed = false;
            for (std::uint32_t v = 0; v < nv; ++v)
                if (wrapOk_[v])
                    for (std::uint32_t u : wrapUsers[v])
                        if (!wrapOk_[u]) {
                            wrapOk_[v] = 0;
                            changed = true;
                            break;
                        }
            // (A candidate with an operand that stays a double is a double too.)
            for (std::uint32_t v = 0; v < nv; ++v)
                if (wrapOk_[v] && cand[v])
                    for (std::uint32_t o : {candOps[v].first, candOps[v].second})
                        if (o != ssa::kNone && cand[o] && !wrapOk_[o]) {
                            wrapOk_[v] = 0;
                            changed = true;
                        }
        }
        for (std::uint32_t v = 0; v < nv; ++v)
            if (wrapOk_[v] && sval_[v].rep == kRepF64) {
                sval_[v].rep = kRepI32;
                intArith_[g.values[v].at] = code_->code[g.values[v].at].opcode() == Op::Div || cand[v];
                dblArith_[g.values[v].at] = 0;
                vDef_[v] = vKnown_[v] = kVInt | kVNotCell;
            }
    }
    // A step by one that cannot overflow (`for (i = a; i < n; i++)`): its operand is below an int32 by a test that every
    // way to it passes. Either the operand is the phi of a loop's head and each edge into the head is the side of a test
    // that says so of the value the edge brings (the test before the loop and the one at its end, as loops are
    // compiled), or the step's block is reached only through such a test of the operand itself.
    {
        noOvf_.assign(nv, 0);
        ovfGuard_.assign(nv, 0);
        auto isI32 = [&](std::uint32_t v) {
            return v != ssa::kNone && (sval_[v].isConst ? JSValue::raw(sval_[v].bits).isInt32() : sval_[v].rep == kRepI32);
        };
        // Whether the edge from block `p` to block `h` says of value `x`: below the largest int32 (`hi`), or above the
        // smallest.
        auto edgeBounds = [&](std::uint32_t p, std::uint32_t h, std::uint32_t x, bool hi) {
            if (p == 0)
                return false;  // (the way in: no test)
            const ssa::Block& pb = g.blocks[p];
            const Ins& in = code_->code[pb.last];
            const Op op = in.opcode();
            if (!(op >= Op::JLt && op <= Op::JNotGe) && !(op >= Op::JLtI && op <= Op::JNotGeI))
                return false;
            const std::int64_t target = opt::jumpTarget(*code_, pb.last);
            const std::uint32_t next = opt::nextOf(*code_, pb.last);
            const std::uint32_t to = g.blocks[h].start;
            if (target < 0 || (std::uint32_t(target) == to) == (next == to))
                return false;
            const bool taken = std::uint32_t(target) == to;
            const bool imm = op >= Op::JLtI && op <= Op::JNotGeI;
            // The relation between the operands, as one of: a < b (0), a <= b (1), a > b (2), a >= b (3).
            int rel;
            switch (op) {
            case Op::JLt: case Op::JLtI: rel = 0; break;
            case Op::JLe: case Op::JLeI: rel = 1; break;
            case Op::JGt: case Op::JGtI: rel = 2; break;
            case Op::JGe: case Op::JGeI: rel = 3; break;
            case Op::JNotLt: case Op::JNotLtI: rel = 3; break;
            case Op::JNotLe: case Op::JNotLeI: rel = 2; break;
            case Op::JNotGt: case Op::JNotGtI: rel = 1; break;
            default: rel = 0; break;  // JNotGe
            }
            // (That is what holds when the jump is taken; a negated test jumps when its relation fails, which between
            // int32s is the opposite one. On the edge not taken the opposite holds.)
            if (!taken)
                rel = 3 - rel;
            const std::uint32_t va = pb.nameOut[in.a], vb = imm ? ssa::kNone : pb.nameOut[in.b];
            // (A parameter the loop's way in checks to be an int32, `LoopGuards::intParams`: the loop runs only when it
            // is one, and what the test says of two numbers it says of them as int32s.)
            const std::vector<std::uint32_t>* checked = g.blocks[h].loopHeader ? &loopGuards_[h].intParams : nullptr;
            auto isInt = [&](std::uint32_t v) {
                return isI32(v) || (checked && v != x && std::find(checked->begin(), checked->end(), v) != checked->end());
            };
            if (!isInt(va) || (!imm && !isInt(vb)))
                return false;
            const std::int32_t k = imm ? std::int32_t(std::int16_t(in.b)) : 0;
            auto constOf = [&](std::uint32_t v, std::int32_t* out) {
                if (v == ssa::kNone || !sval_[v].isConst)
                    return false;
                *out = JSValue::raw(sval_[v].bits).asInt32();
                return true;
            };
            std::int32_t kb = k;
            const bool bConst = imm || constOf(vb, &kb);
            std::int32_t ka = 0;
            const bool aConst = constOf(va, &ka);
            if (va == x) {
                // x rel b
                if (hi)
                    return rel == 0 || (rel == 1 && bConst && kb < 2147483647);
                return rel == 2 || (rel == 3 && bConst && kb > -2147483647 - 1);
            }
            if (!imm && vb == x) {
                // a rel x
                if (hi)
                    return rel == 2 || (rel == 3 && aConst && ka < 2147483647);
                return rel == 0 || (rel == 1 && aConst && ka > -2147483647 - 1);
            }
            return false;
        };
        auto bounded = [&](std::uint32_t b, std::uint32_t x, bool hi) {
            if (x == ssa::kNone || sval_[x].isConst || sval_[x].rep != kRepI32)
                return 0;
            // Through blocks with one way in, up to the test.
            std::uint32_t at = b;
            for (int depth = 0; depth < 6; ++depth) {
                const ssa::Block& bl = g.blocks[at];
                if (bl.loopHeader || bl.preds.size() != 1 || !g.blocks[bl.preds[0]].reached)
                    break;
                if (edgeBounds(bl.preds[0], at, x, hi))
                    return 1;
                at = bl.preds[0];
            }
            // The phi of a loop's head: every edge in.
            const ssa::Value& sv = g.values[x];
            if (sv.kind != ssa::Value::Phi)
                return 0;
            std::uint32_t h = ssa::kNone;
            for (std::uint32_t c = 1; c < nb && h == ssa::kNone; ++c)
                if (g.blocks[c].reached && g.blocks[c].loopHeader &&
                    std::find(g.blocks[c].phis.begin(), g.blocks[c].phis.end(), x) != g.blocks[c].phis.end())
                    h = c;
            if (h == ssa::kNone || sv.in.size() != g.blocks[h].preds.size())
                return 0;
            for (std::size_t k = 0; k < sv.in.size(); ++k) {
                const std::uint32_t p = g.blocks[h].preds[k], in = sv.in[k];
                if (!g.blocks[p].reached)
                    continue;
                if (in == ssa::kNone)
                    return 0;
                if (sval_[in].isConst) {
                    const JSValue c = JSValue::raw(sval_[in].bits);
                    if (!c.isInt32() || c.asInt32() == (hi ? 2147483647 : -2147483647 - 1))
                        return 0;
                    continue;
                }
                if (!edgeBounds(p, h, in, hi))
                    return 0;
            }
            return 2;
        };
        for (std::uint32_t b = 1; b < nb; ++b) {
            const ssa::Block& bl = g.blocks[b];
            if (!bl.reached)
                continue;
            std::vector<std::uint32_t> names = bl.nameIn;
            for (std::uint32_t i = bl.start; i < bl.end; i = opt::nextOf(*code_, i)) {
                const Ins& in = code_->code[i];
                const Op op = in.opcode();
                if (op == Op::Mov) {
                    names[in.a] = names[in.b];
                    continue;
                }
                const opt::Effects& e = ssa_->eff[i];
                const std::uint32_t d = g.defBase[i];
                if ((op == Op::Inc || op == Op::Dec) && d != ssa::kNone && !sval_[d].isConst && sval_[d].rep == kRepI32 &&
                    intArith_[i]) {
                    const std::uint32_t x = names[in.b];
                    if (const int how = bounded(b, x, op == Op::Inc)) {
                        noOvf_[d] = 1;
                        if (how == 2)
                            ovfGuard_[x] |= op == Op::Inc ? 1 : 2;
                    }
                }
                for (std::size_t w = 0; w < e.wr.size(); ++w)
                    if (d != ssa::kNone)
                        names[e.wr[w]] = d + std::uint32_t(w);
            }
        }
    }
    // Int32 values that are never below zero: a fixpoint from the most hopeful guess (every phi), as long as each
    // input of a phi and each operand that matters is one too. Overflow leaves, so a sum of two stays one.
    {
        nonNeg_.assign(nv, 0);
        std::vector<std::vector<std::uint32_t>> ops(nv);
        std::vector<std::uint8_t> kindOf(nv, 0);  // 1 always, 2 when every operand is, 3 when one operand is (`&`)
        for (std::uint32_t v = 0; v < nv; ++v)
            if (sval_[v].isConst) {
                const JSValue k = JSValue::raw(sval_[v].bits);
                nonNeg_[v] = k.isInt32() && k.asInt32() >= 0;
            } else if (g.values[v].kind == ssa::Value::Phi && sval_[v].rep == kRepI32) {
                nonNeg_[v] = 1;
                kindOf[v] = 2;
                for (std::uint32_t in : g.values[v].in)
                    if (in != v)
                        ops[v].push_back(in);
            }
        for (std::uint32_t b = 1; b < nb; ++b) {
            const ssa::Block& bl = g.blocks[b];
            if (!bl.reached)
                continue;
            std::vector<std::uint32_t> names = bl.nameIn;
            for (std::uint32_t i = bl.start; i < bl.end; i = opt::nextOf(*code_, i)) {
                const Ins& in = code_->code[i];
                const Op op = in.opcode();
                const opt::Effects& e = ssa_->eff[i];
                const std::uint32_t d = g.defBase[i];
                if (d != ssa::kNone && sval_[d].rep == kRepI32) {
                    const std::int32_t imm = std::int32_t(std::int16_t(in.c));
                    std::uint8_t k = 0;
                    if (op == Op::ModI || op == Op::Mod || op == Op::UShrI || op == Op::UShr || ssaLengthSite(i) || (op == Op::BitAndI && imm >= 0))
                        k = 1;
                    else if (((op == Op::Inc || (op == Op::AddI && imm >= 0) || op == Op::Add || (op == Op::MulI && imm >= 0) ||
                               op == Op::Mul || op == Op::Div) && !wrapOk_[d]) || (op == Op::ShrI && (imm & 31) != 0))
                        k = 2;  // (a sum or a product that may wrap can turn negative)
                    else if (op == Op::BitAnd)
                        k = 3;
                    if (k) {
                        kindOf[d] = k;
                        nonNeg_[d] = 1;
                        for (std::uint16_t r : e.rd)
                            ops[d].push_back(names[r]);
                    }
                }
                if (op == Op::Mov) {
                    names[in.a] = names[in.b];
                    continue;
                }
                for (std::size_t w = 0; w < e.wr.size(); ++w)
                    names[e.wr[w]] = g.defBase[i] + std::uint32_t(w);
            }
        }
        for (bool changed = true; changed;) {
            changed = false;
            for (std::uint32_t v = 0; v < nv; ++v) {
                if (!nonNeg_[v] || kindOf[v] < 2)
                    continue;
                bool all = true, any = false;
                for (std::uint32_t o : ops[v]) {
                    const bool nn = o != ssa::kNone && nonNeg_[o];
                    all = all && nn;
                    any = any || nn;
                }
                if (kindOf[v] == 2 ? !all : !any) {
                    nonNeg_[v] = 0;
                    changed = true;
                }
            }
        }
        // Not run (no code, no value): not trusted.
        for (std::uint32_t v = 0; v < nv; ++v)
            if (g.values[v].kind == ssa::Value::Entry)
                nonNeg_[v] = 0;
    }
    // An element read `a[i]` whose index the loop's test has put below `a.length` (`for (i = 0; i < a.length; i++)`)
    // makes no test of the index: the index is never below zero, and every way to the read is the side of `i < L` where
    // `L` is `a.length` read of the same value with nothing between that read and this one that can change an array (a
    // move, a constant, arithmetic in place). When `a` is an array at the read (its kind is tested there), `L` was its
    // length. A way in from the baseline code at the loop's head came through the same test.
    {
        noBound_.assign(n_, 0);
        // Whether the instructions of block `b` from `from` up to `to` leave every array as it is. `strict`: also
        // when run by the baseline code (arithmetic may call there).
        auto quiet = [&](std::uint32_t from, std::uint32_t to, bool strict) {
            for (std::uint32_t i = from; i < to; i = opt::nextOf(*code_, i)) {
                const Op op = code_->code[i].opcode();
                if (op == Op::Mov || op == Op::LoadInt)
                    continue;
                // (A global the code reads as a constant: nothing is run for it.)
                if (!strict && op == Op::GetGlobal && g.defBase[i] != ssa::kNone && sval_[g.defBase[i]].isConst)
                    continue;
                if (!strict && (intArith_[i] || dblArith_[i]) &&
                    (op == Op::Add || op == Op::Sub || op == Op::Mul || op == Op::AddI || op == Op::SubI || op == Op::MulI ||
                     op == Op::Inc || op == Op::Dec || op == Op::BitAnd || op == Op::BitOr || op == Op::BitXor ||
                     op == Op::BitAndI || op == Op::BitOrI || op == Op::BitXorI || op == Op::ShlI || op == Op::ShrI))
                    continue;
                return false;
            }
            return true;
        };
        // Whether the edge from block `p` to block `h` says `x < a.length`.
        auto edgeBelowLength = [&](std::uint32_t p, std::uint32_t h, std::uint32_t x, std::uint32_t arr) {
            if (p == 0 || x == ssa::kNone)
                return false;
            const ssa::Block& pb = g.blocks[p];
            const Ins& in = code_->code[pb.last];
            const Op op = in.opcode();
            if (!(op >= Op::JLt && op <= Op::JNotGe))
                return false;
            const std::int64_t target = opt::jumpTarget(*code_, pb.last);
            const std::uint32_t next = opt::nextOf(*code_, pb.last);
            const std::uint32_t to = g.blocks[h].start;
            if (target < 0 || (std::uint32_t(target) == to) == (next == to))
                return false;
            int rel;  // a < b (0), a <= b (1), a > b (2), a >= b (3): what holds on the edge
            switch (op) {
            case Op::JLt: rel = 0; break;
            case Op::JLe: rel = 1; break;
            case Op::JGt: rel = 2; break;
            case Op::JGe: rel = 3; break;
            case Op::JNotLt: rel = 3; break;
            case Op::JNotLe: rel = 2; break;
            case Op::JNotGt: rel = 1; break;
            default: rel = 0; break;  // JNotGe
            }
            if (std::uint32_t(target) != to)
                rel = 3 - rel;
            const std::uint32_t va = pb.nameOut[in.a], vb = pb.nameOut[in.b];
            std::uint32_t len;
            if (va == x && rel == 0)
                len = vb;
            else if (vb == x && rel == 2)
                len = va;
            else
                return false;
            // (Negated tests are the opposite relation between int32s only.)
            const bool xInt = sval_[x].isConst ? JSValue::raw(sval_[x].bits).isInt32() : sval_[x].rep == kRepI32;
            if (len == ssa::kNone || sval_[len].isConst || sval_[len].rep != kRepI32 || !xInt || g.values[len].kind != ssa::Value::Def)
                return false;
            const std::uint32_t at = g.values[len].at;
            if (at < pb.start || at >= pb.last || !ssaLengthSite(at))
                return false;
            // The value `length` was read of: the names at that read.
            std::vector<std::uint32_t> names = pb.nameIn;
            for (std::uint32_t i = pb.start; i < at; i = opt::nextOf(*code_, i)) {
                const Ins& pi = code_->code[i];
                if (pi.opcode() == Op::Mov) {
                    names[pi.a] = names[pi.b];
                    continue;
                }
                const opt::Effects& e = ssa_->eff[i];
                for (std::size_t w = 0; w < e.wr.size(); ++w)
                    if (g.defBase[i] != ssa::kNone)
                        names[e.wr[w]] = g.defBase[i] + std::uint32_t(w);
            }
            // (The same value, or the same constant: a global read twice.)
            const std::uint32_t of = names[code_->code[at].b];
            if (of != arr && !(of != ssa::kNone && sval_[of].isConst && sval_[arr].isConst && sval_[of].bits == sval_[arr].bits))
                return false;
            return quiet(opt::nextOf(*code_, at), pb.last, true);
        };
        for (std::uint32_t b = 1; b < nb; ++b) {
            const ssa::Block& bl = g.blocks[b];
            if (!bl.reached)
                continue;
            std::vector<std::uint32_t> names = bl.nameIn;
            for (std::uint32_t i = bl.start; i < bl.end; i = opt::nextOf(*code_, i)) {
                const Ins& in = code_->code[i];
                const Op op = in.opcode();
                if (op == Op::Mov) {
                    names[in.a] = names[in.b];
                    continue;
                }
                ElemKind kind;
                if (op == Op::GetElem && !ssaPrivateSite(i) && ssaElemPlan(i, false, &kind) == 1 &&
                    quiet(bl.start, i, false)) {
                    const std::uint32_t arr = names[in.b], x = names[in.c];
                    if (arr != ssa::kNone && x != ssa::kNone && !sval_[x].isConst && sval_[x].rep == kRepI32 && nonNeg_[x]) {
                        bool ok = false;
                        const ssa::Value& sv = g.values[x];
                        if (!bl.loopHeader && bl.preds.size() == 1 && g.blocks[bl.preds[0]].reached) {
                            ok = edgeBelowLength(bl.preds[0], b, x, arr);
                        } else if (bl.loopHeader && sv.kind == ssa::Value::Phi && sv.in.size() == bl.preds.size() &&
                                   std::find(bl.phis.begin(), bl.phis.end(), x) != bl.phis.end()) {
                            ok = true;
                            bool any = false;
                            for (std::size_t k = 0; k < sv.in.size() && ok; ++k) {
                                if (!g.blocks[bl.preds[k]].reached)
                                    continue;
                                any = true;
                                ok = edgeBelowLength(bl.preds[k], b, sv.in[k], arr);
                            }
                            ok = ok && any;
                        }
                        if (ok)
                            noBound_[i] = 1;
                    }
                }
                const opt::Effects& e = ssa_->eff[i];
                for (std::size_t w = 0; w < e.wr.size(); ++w)
                    if (g.defBase[i] != ssa::kNone)
                        names[e.wr[w]] = g.defBase[i] + std::uint32_t(w);
            }
        }
    }
    // Registers whose slots never hold a cell: above the parameters, every value of them a number or a constant that is
    // no cell, and no call's argument (a callee may assign its parameters).
    neverCell_.assign(code_->nregs, 0);
    for (unsigned r = firstLocal(); r < code_->nregs; ++r)
        neverCell_[r] = 1;
    for (std::uint32_t v = g.nregs; v < nv; ++v) {
        const unsigned r = g.values[v].reg;
        if (r >= code_->nregs || !neverCell_[r])
            continue;
        const SVal& sv = sval_[v];
        if (sv.isConst ? JSValue::raw(sv.bits).isCell() : sv.rep == kRepTagged)
            neverCell_[r] = 0;
    }
    for (std::uint32_t i = 0; i < n_; i = opt::nextOf(*code_, i)) {
        const Ins& in = code_->code[i];
        const Op op = in.opcode();
        if (op == Op::Call || op == Op::New || op == Op::SuperCall || op == Op::CallSpread || op == Op::NewSpread)
            for (unsigned r = in.b + 1u; r <= in.b + 1u + in.c && r < code_->nregs; ++r)
                neverCell_[r] = 0;
        const opt::Effects& e = ssa_->eff[i];
        if (!e.ok)
            std::fill(neverCell_.begin(), neverCell_.end(), std::uint8_t(0));
    }
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    if (std::getenv("SSA_REPS"))
        for (std::uint32_t v = g.nregs; v < nv; ++v)
            if (!sval_[v].isConst && sval_[v].rep != kRepTagged) {
                const ssa::Value& sv = g.values[v];
                std::fprintf(stderr, "v%u r%u %s @%u %s\n", v, unsigned(sv.reg), sv.kind == ssa::Value::Phi ? "phi" : "def",
                             unsigned(sv.at), sval_[v].rep == kRepI32 ? "i32" : "f64");
            }
#endif
    // In place or not, with names as the code will have them; then where each value is first and last needed.
    std::vector<std::int32_t> first(nv, INT32_MAX), last(nv, -1);
    std::vector<std::int32_t> clob;
    auto touch = [&](std::uint32_t v, std::int32_t at) {
        if (v == ssa::kNone || sval_[v].isConst)
            return;
        if (v < virt_.size() && virt_[v]) {
            // An object never made: where it is alive, so is what an exit would make it of.
            for (const VirtField& f : virtObjs_[virtOf_[v]].fields)
                if (f.value != ssa::kNone && !sval_[f.value].isConst) {
                    first[f.value] = std::min(first[f.value], at);
                    last[f.value] = std::max(last[f.value], at);
                }
            return;
        }
        if (v < virtFeeds_.size())
            for (std::uint32_t x : virtFeeds_[v])  // (what a loop's phi of objects never made takes from it on the way in)
                if (!sval_[x].isConst) {
                    first[x] = std::min(first[x], at);
                    last[x] = std::max(last[x], at);
                }
        first[v] = std::min(first[v], at);
        last[v] = std::max(last[v], at);
    };
    std::int32_t pos = 0;
    usePos_.assign(n_, 0);
    std::vector<std::pair<std::int32_t, std::int32_t>> blockPos(nb, {-1, -1});
    std::vector<std::vector<std::int32_t>> uses(nv);
    // A value a later read was replaced by (`ssaLoadElim`) is needed from where it is made, whether or not the register
    // it was read into lives on: without this its interval starts at that read, and the register is free to be given to
    // another value in between.
    std::vector<std::uint8_t> reread(nv, 0);
    for (std::uint32_t i = 0; i < n_; ++i)
        if (elim_[i] && g.defBase[i] != ssa::kNone && g.defBase[i] < nv)
            reread[g.defBase[i]] = 1;
    for (std::uint32_t b = 1; b < nb; ++b) {
        const ssa::Block& bl = g.blocks[b];
        if (!bl.reached)
            continue;
        const std::int32_t start = pos++;
        blockPos[b].first = start;
        if (b == 1)
            // The way in (block 0) ends here: what it gives block 1's phis is needed until then.
            for (std::uint32_t p : bl.phis)
                for (std::size_t q = 0; q < bl.preds.size(); ++q)
                    if (bl.preds[q] == 0)
                        touch(g.values[p].in[q], start);
        for (unsigned r = 0; r < code_->nregs; ++r)
            if (ssa::bitTest(bl.liveIn, r))
                touch(bl.nameIn[r], start);
        for (std::uint32_t p : bl.phis)
            touch(p, start);
        name_ = bl.nameIn;
        std::size_t k = 0;
        for (std::uint32_t i = bl.start; i < bl.end; i = opt::nextOf(*code_, i), ++k) {
            const Ins& in = code_->code[i];
            const std::int32_t use = pos++, def = pos++;
            usePos_[i] = use;
            const opt::Effects& e = ssa_->eff[i];
            for (std::uint16_t r : g.held(i))
                touch(name_[r], use);
            for (std::uint16_t r : e.rd)
            {
                touch(name_[r], use);
                // (A copy reads nothing in the code: what reads the copy reads the value.)
                if (name_[r] != ssa::kNone && !sval_[name_[r]].isConst && in.opcode() != Op::Mov)
                    uses[name_[r]].push_back(use);
            }
            native_[i] = ssaNative(i);
            if (!native_[i] && !ssa::stops(in.opcode()))  // (after a stop every value is read from the frame again)
                clob.push_back(use);
            if (in.opcode() == Op::Mov) {
                name_[in.a] = name_[in.b];
                continue;
            }
            for (std::size_t w = 0; w < e.wr.size(); ++w) {
                const std::uint32_t v = g.defBase[i] + std::uint32_t(w);
                name_[e.wr[w]] = v;
                if (ssa::bitTest(liveAfter[b][k], e.wr[w]) || reread[v])
                    touch(v, def);
            }
            const Op op = in.opcode();
            if (native_[i] && (op == Op::Lt || op == Op::Le || op == Op::Gt || op == Op::Ge || op == Op::Eq ||
                               op == Op::Ne || op == Op::StrictEq || op == Op::StrictNe || op == Op::InstanceOf)) {
                vDef_[g.defBase[i]] = kVBool | kVNotCell;
                vKnown_[g.defBase[i]] = kVBool | kVNotCell;
            }
        }
        const std::int32_t end = pos++;
        blockPos[b].second = end;
        for (unsigned r = 0; r < code_->nregs; ++r)
            if (ssa::bitTest(bl.liveOut, r))
                touch(name_[r], end);
    }
    std::sort(clob.begin(), clob.end());
    // A global read in a loop that clobbers nothing and writes no global, its register written by nothing else there:
    // read once on the way in (the outermost such loop), its value alive in all of the loop.
    ssaHoisted_.assign(n_, 0);
    slotCarried_.assign(nv, 0);
    hoistedIs_.assign(nv, 0);
    constKindRep_.assign(n_, ssa::kNone);
    constKindBit_.assign(n_, 0);
    aliasChecks_.clear();
    constSiteRep_.assign(n_, ssa::kNone);
    constSiteShape_.assign(n_, 0);
    constRep_.assign(nv, ssa::kNone);
    codeKnown_.assign(n_, 0);
    newKnown_.assign(n_, 0);
    // An array of int32s or of doubles a loop reads or writes elements of in place and does not replace, where every
    // such place has met that kind only: the kind is checked once on the way in. Only the runtime changes a kind, and a
    // loop whose instructions are all made here reaches the runtime by cold paths only, which check again.
    for (std::uint32_t h = 1; h < nb && ssaOn_ >= 2; ++h) {
        const ssa::Block& hb = g.blocks[h];
        if (!hb.reached || !hb.loopHeader || !guarded(h))
            continue;
        // Boxed values in registers the loop does not write that a sum, difference, product or quotient made as a double
        // reads (`LoopGuards::nums`; those that get no register are dropped where the registers are given).
        for (std::uint32_t i = hb.start; i < hb.loopEnd; i = opt::nextOf(*code_, i)) {
            const Ins& in = code_->code[i];
            const Op op = in.opcode();
            const bool rr = op == Op::Add || op == Op::Sub || op == Op::Mul || op == Op::Div;
            if (!rr && op != Op::AddI && op != Op::SubI && op != Op::MulI)
                continue;
            if (const std::uint32_t d = g.defBase[i]; d == ssa::kNone || sval_[d].isConst || sval_[d].rep != kRepF64)
                continue;
            for (unsigned r : {unsigned(in.b), rr ? unsigned(in.c) : unsigned(in.b)}) {
                // (Through the copies the loop makes of it: the value of a register the loop does not write.)
                const std::uint32_t v = r < code_->nregs ? ssaValueBefore(i, r) : ssa::kNone;
                bool kept = false;
                for (unsigned q = 0; q < code_->nregs && v != ssa::kNone && !kept; ++q)
                    kept = hb.nameIn[q] == v && !ssa::bitTest(g.loopWrites[h], q);
                if (!kept)
                    continue;
                LoopGuards& lg = loopGuards_[h];
                if (v == ssa::kNone || sval_[v].isConst || sval_[v].rep != kRepTagged ||
                    std::find(lg.nums.begin(), lg.nums.end(), v) != lg.nums.end() ||
                    std::find(lg.intParams.begin(), lg.intParams.end(), v) != lg.intParams.end())
                    continue;
                lg.nums.push_back(v);
            }
        }
        // Prototype getters run in place whose receiver the loop does not replace: in a loop that changes no shape, each is
        // tested once on the way in, and the way its test fails (the read the long way) is not run in the loop: the scans
        // of the loop below pass over it (`LoopGuards::miss`). A site an enclosing loop tests is passed over the same way.
        {
            LoopGuards& lg = loopGuards_[h];
            std::vector<std::pair<std::uint32_t, std::uint32_t>> found;
            const std::size_t had = lg.miss.size();
            for (std::uint32_t i = hb.start; i < hb.loopEnd; i = opt::nextOf(*code_, i)) {
                const Ins& in = code_->code[i];
                std::uint32_t from, to;
                // (And the list test of a spread call or `apply` run in place, of a list the loop does not replace: no
                // shape changes there, and nothing that sets an element or a length either.)
                if ((in.opcode() != Op::JNotGetter && in.opcode() != Op::JNotArgs) || !ssaGetterMiss(i, from, to) || to > hb.loopEnd)
                    continue;
                if (getterKnown_[i]) {
                    lg.miss.emplace_back(from, to);
                    continue;
                }
                std::uint32_t v = hb.nameIn[in.a];
                if (in.opcode() == Op::JNotArgs) {
                    // (The list is mostly a copy made for the call, of a register the loop does not write.)
                    const std::uint32_t at = ssaValueBefore(i, in.a);
                    v = ssa::kNone;
                    for (unsigned r = 0; r < code_->nregs && at != ssa::kNone && v == ssa::kNone; ++r)
                        if (hb.nameIn[r] == at && !ssa::bitTest(g.loopWrites[h], r))
                            v = at;
                    if (v == ssa::kNone || sval_[v].isConst || !vm_.arrayRootShape)
                        continue;
                } else if (v == ssa::kNone || ssa::bitTest(g.loopWrites[h], in.a) || sval_[v].isConst || !getterEntry(i)) {
                    continue;
                }
                found.emplace_back(v, i);
                lg.miss.emplace_back(from, to);
            }
            if (!found.empty()) {
                if (ssaLoopKeepsShapes(h)) {
                    for (const auto& [v, i] : found) {
                        lg.getters.emplace_back(v, i);
                        getterKnown_[i] = 1;
                    }
                } else {
                    // (Not tested on the way in: its way back to the runtime is the loop's too.)
                    lg.miss.resize(had);
                    for (std::uint32_t i = hb.start; i < hb.loopEnd; i = opt::nextOf(*code_, i)) {
                        std::uint32_t from, to;
                        if ((code_->code[i].opcode() == Op::JNotGetter || code_->code[i].opcode() == Op::JNotArgs) && getterKnown_[i] &&
                            ssaGetterMiss(i, from, to) && to <= hb.loopEnd)
                            lg.miss.emplace_back(from, to);
                    }
                }
            }
        }
        bool clean = true;
        for (std::uint32_t i = hb.start; i < hb.loopEnd && clean; i = ssaLoopNext(h, i))
            // (not in this code: a guard's call the long way, which the guard leaves for)
            clean = native_[i] != 0 || (i < g.blockOf.size() && g.blockOf[i] != ssa::kNone && !g.blocks[g.blockOf[i]].reached);
        if (!clean)
            continue;
        std::vector<KindGuard> found;
        std::vector<std::pair<std::uint32_t, std::uint32_t>> constSites;  // (access, the constant array's value in `found`)
        for (std::uint32_t i = hb.start; i < hb.loopEnd; i = ssaLoopNext(h, i)) {
            const Op op = code_->code[i].opcode();
            ElemKind kind;
            if ((op != Op::GetElem && op != Op::PutElem) || ssaElemPlan(i, op == Op::PutElem, &kind) != 1)
                continue;
            const unsigned r = op == Op::GetElem ? code_->code[i].b : code_->code[i].a;
            std::uint32_t v = hb.nameIn[r];
            if (v == ssa::kNone || ssa::bitTest(g.loopWrites[h], r) || sval_[v].isConst) {
                // A constant array, read anew in each round: the same object, under the first value met for it.
                const std::uint32_t at = ssaValueBefore(i, r);
                if (at == ssa::kNone || !sval_[at].isConst || !isObject(JSValue::raw(sval_[at].bits)) ||
                    asObject(JSValue::raw(sval_[at].bits))->cls() != ObjClass::Array)
                    continue;
                v = at;
                for (const KindGuard& k : found)
                    if (sval_[k.first].isConst && sval_[k.first].bits == sval_[at].bits)
                        v = k.first;
                constSites.emplace_back(i, v);
            }
            const std::uint8_t ks = ssaElemKinds(i);
            const std::uint8_t bit = ks == elemprof::kNumArray ? kVNumArr : ks == elemprof::kIntArray ? kVIntArr : std::uint8_t(0);
            auto it = std::find_if(found.begin(), found.end(), [&](const KindGuard& k) { return k.first == v; });
            if (it == found.end())
                found.emplace_back(v, bit);
            else if (it->second != bit)
                it->second = 0;
        }
        for (const KindGuard& k : found)
            if (k.second)
                loopGuards_[h].kinds.push_back(k);
        for (const auto& [site, rep] : constSites)
            for (const KindGuard& k : found)
                if (k.first == rep && k.second && constKindRep_[site] == ssa::kNone) {
                    constKindRep_[site] = rep;
                    constKindBit_[site] = k.second;
                }
        if (!loopGuards_[h].kinds.empty())
            kindLoops_.push_back(h);
        // With stores into properties the objects have, the shapes still hold; what the stored slots hold does not, so
        // the reads of those are not hoisted, and nothing is that asks for more than shapes (`strict`).
        const bool strict = ssaLoopKeepsShapes(h);
        if (!strict && !ssaLoopKeepsShapes(h, true))
            continue;
        // In a loop that stores nothing, no array changes: `a.length` of an array the loop does not replace is read once
        // on the way in, as a slot is (`LoopGuards::kLenIndex`). The array is a constant one, or a value whose elements
        // the loop reads as an array's (it is checked to be one on the way in).
        std::vector<LoopGuards::Prop> lens;
        for (std::uint32_t i = hb.start; strict && i < hb.loopEnd; i = ssaLoopNext(h, i)) {
            if (!ssaLengthSite(i) || g.defBase[i] == ssa::kNone || sval_[g.defBase[i]].isConst)
                continue;
            const unsigned r = code_->code[i].b;
            std::uint32_t v = hb.nameIn[r];
            if (v == ssa::kNone || ssa::bitTest(g.loopWrites[h], r)) {
                const std::uint32_t at = ssaValueBefore(i, r);
                v = ssa::kNone;
                for (unsigned q = 0; q < code_->nregs && at != ssa::kNone && v == ssa::kNone; ++q)
                    if (hb.nameIn[q] == at && !ssa::bitTest(g.loopWrites[h], q))
                        v = at;
                if (v == ssa::kNone && at != ssa::kNone && sval_[at].isConst)
                    v = at;
            }
            if (v == ssa::kNone)
                continue;
            if (sval_[v].isConst) {
                const JSValue c = JSValue::raw(sval_[v].bits);
                if (!isObject(c) || (asObject(c)->cls() != ObjClass::Array && asObject(c)->cls() < ObjClass::IntArray))
                    continue;
            } else {
                bool read = false;
                for (std::uint32_t j = hb.start; j < hb.loopEnd && !read; j = ssaLoopNext(h, j)) {
                    ElemKind kind;
                    read = code_->code[j].opcode() == Op::GetElem && ssaElemPlan(j, false, &kind) == 1 &&
                           ssaValueBefore(j, code_->code[j].b) == v;
                }
                if (!read)
                    continue;
            }
            lens.push_back({i, v, 0, LoopGuards::kLenIndex});
        }
        std::vector<std::pair<std::uint32_t, std::uint32_t>> stored;  // (shape, slot) of each store; shape 0: any
        if (!strict)
            for (std::uint32_t i = hb.start; i < hb.loopEnd; i = ssaLoopNext(h, i)) {
                if (code_->code[i].opcode() != Op::PutProp)
                    continue;
                const InlineCache& ic = code_->caches[code_->code[i + 1].a];
                stored.emplace_back(ic.pad ? 0 : ic.shape, ic.index);
            }
        std::vector<std::pair<std::uint32_t, std::uint32_t>> shapes;
        std::vector<LoopGuards::Prop> props;
        // Constant objects the loop reads or stores properties of, each under the first value met for it: the one shape
        // its sites take (0: more than one, or a site that takes several), and the sites.
        struct ConstObj
        {
            std::uint32_t rep, shape;
            std::vector<std::uint32_t> sites;
        };
        std::vector<ConstObj> consts;
        auto constSeen = [&](std::uint32_t v, std::uint32_t site, std::uint32_t shape) {
            auto it = std::find_if(consts.begin(), consts.end(), [&](const ConstObj& c) { return sval_[c.rep].bits == sval_[v].bits; });
            if (it == consts.end()) {
                consts.push_back(ConstObj{v, shape, {}});
                it = consts.end() - 1;
            } else if (it->shape != shape) {
                it->shape = 0;
            }
            it->sites.push_back(site);
            constRep_[v] = it->rep;
            return it->rep;
        };
        // The value the one store of the loop into slot (`shape`, `index`) stores, when the slot can stand in a register
        // around the loop for read `i` of object `v` (`LoopGuards::Prop::carry`): read and store are in the head block
        // (run once a round, the read first), the store is of the same object, both values are numbers of one
        // representation, and no loop is inside (a way in there would read the slot after the store).
        std::vector<std::pair<std::uint32_t, std::uint32_t>> carryAlias;  // (store, the read's object): `aliasChecks_`
        std::vector<std::uint32_t> guardedObjs;
        auto carriedBy = [&](std::uint32_t i, std::uint32_t v, std::uint32_t shape, std::uint32_t index) {
            const std::uint32_t d = g.defBase[i];
            if (d == ssa::kNone || sval_[d].isConst)
                return ssa::kNone;
            bool inner = false;
            for (std::uint32_t b = h + 1; b < nb && g.blocks[b].start < hb.loopEnd; ++b)
                inner = inner || (g.blocks[b].reached && g.blocks[b].loopHeader);
            const bool canCarry = sval_[d].rep != kRepTagged && i < g.blockOf.size() && g.blockOf[i] == h && !inner;
            auto same = [&](std::uint32_t o) {
                return o == v || (o != ssa::kNone && sval_[o].isConst && sval_[v].isConst && sval_[o].bits == sval_[v].bits);
            };
            // The one store through this object; the stores through other values (which may be this object: each checks
            // that it is not, `aliasChecks_`).
            std::uint32_t at = ssa::kNone;
            std::vector<std::uint32_t> others;
            for (std::uint32_t j = hb.start; j < hb.loopEnd; j = ssaLoopNext(h, j)) {
                if (code_->code[j].opcode() != Op::PutProp)
                    continue;
                const InlineCache& ic = code_->caches[code_->code[j + 1].a];
                if (ic.pad)
                    return ssa::kNone;
                if (ic.shape != shape || ic.index != index)
                    continue;
                const std::uint32_t o = ssaValueBefore(j, code_->code[j].a);
                if (o == ssa::kNone)
                    return ssa::kNone;
                if (!same(o)) {
                    if (sval_[o].isConst && sval_[v].isConst)
                        continue;  // (two constants: two objects)
                    others.push_back(j);
                    continue;
                }
                if (at != ssa::kNone || !canCarry)
                    return ssa::kNone;
                at = j;
            }
            std::uint32_t w = d;  // (no store through this object: the slot holds what it held, when no other store is it)
            if (at != ssa::kNone) {
                if (at < i || at >= g.blockOf.size() || g.blockOf[at] != h)
                    return ssa::kNone;
                w = ssaValueBefore(at, code_->code[at].c);
                if (w == ssa::kNone || w == d || sval_[w].isConst || sval_[w].rep != sval_[d].rep)
                    return ssa::kNone;
            }
            for (std::uint32_t j : others)
                if (std::find(carryAlias.begin(), carryAlias.end(), std::make_pair(j, v)) == carryAlias.end())
                    carryAlias.emplace_back(j, v);
            return w;
        };
        for (std::uint32_t i = hb.start; i < hb.loopEnd; i = ssaLoopNext(h, i)) {
            if (code_->code[i].opcode() != Op::GetProp || sval_[g.defBase[i]].isConst)
                continue;
            const unsigned r = code_->code[i].b;
            std::uint32_t v = hb.nameIn[r];
            if (v == ssa::kNone || ssa::bitTest(g.loopWrites[h], r)) {
                // (A receiver copied anew in each round, `o.m()` run in place: the value of a register the loop does not
                // write.)
                const std::uint32_t at = ssaValueBefore(i, r);
                v = ssa::kNone;
                for (unsigned q = 0; q < code_->nregs && at != ssa::kNone && v == ssa::kNone; ++q)
                    if (hb.nameIn[q] == at && !ssa::bitTest(g.loopWrites[h], q))
                        v = at;
                if (v == ssa::kNone && at != ssa::kNone && sval_[at].isConst)
                    v = at;  // (a constant object, read anew in each round: the same object)
            }
            if (v == ssa::kNone)
                continue;
            const std::vector<ReadEntry> es = ssaReadEntries(i);
            const std::uint32_t shape = es.size() == 1 && !es[0].absent && !es[0].view ? es[0].shape : 0;
            if (sval_[v].isConst) {
                if (!isObject(JSValue::raw(sval_[v].bits)))
                    continue;
                v = constSeen(v, i, shape);
            } else {
                auto it = std::find_if(shapes.begin(), shapes.end(), [&](const auto& s) { return s.first == v; });
                if (it == shapes.end())
                    shapes.emplace_back(v, shape);
                else if (it->second != shape)
                    it->second = 0;
            }
            const bool written = std::any_of(stored.begin(), stored.end(), [&](const auto& w) {
                return w.first == 0 || (w.first == shape && w.second == es[0].index);
            });
            if (shape && !es[0].holder && !es[0].watched && !es[0].validity && !written)
                props.push_back({i, v, shape, es[0].index});
            else if (shape && !es[0].holder && !es[0].watched && !es[0].validity)
                if (const std::uint32_t w = carriedBy(i, v, shape, es[0].index); w != ssa::kNone) {
                    props.push_back({i, v, shape, es[0].index, w == g.defBase[i] ? ssa::kNone : w});
                    guardedObjs.push_back(v);
                }
        }
        for (const auto& s : shapes)
            if (s.second)
                loopGuards_[h].shapes.push_back(s);
        // (The stores of the loop into constant objects take the shape too, or the object is left out.)
        for (std::uint32_t j = hb.start; j < hb.loopEnd && !consts.empty(); j = ssaLoopNext(h, j)) {
            if (code_->code[j].opcode() != Op::PutProp)
                continue;
            const std::uint32_t o = ssaValueBefore(j, code_->code[j].a);
            if (o == ssa::kNone || !sval_[o].isConst || !isObject(JSValue::raw(sval_[o].bits)))
                continue;
            const InlineCache& ic = code_->caches[code_->code[j + 1].a];
            constSeen(o, j, ic.pad ? 0 : ic.shape);
        }
        for (const ConstObj& c : consts) {
            if (!c.shape)
                continue;
            loopGuards_[h].shapes.emplace_back(c.rep, c.shape);
            for (std::uint32_t site : c.sites) {
                constSiteRep_[site] = c.rep;
                constSiteShape_[site] = c.shape;
            }
        }
        // (The loop stores no property and calls nothing: what such an object holds is what it held on the way in.)
        std::uint32_t lastB = h;
        for (std::uint32_t b = h + 1; b < nb && g.blocks[b].start < hb.loopEnd; ++b)
            if (g.blocks[b].reached)
                lastB = b;
        props.insert(props.end(), lens.begin(), lens.end());
        for (const LoopGuards::Prop& p : props) {
            const std::uint32_t d = g.defBase[p.at];
            if (ssaHoisted_[p.at] || elim_[p.at] || d == ssa::kNone || sval_[d].isConst ||
                (p.index != LoopGuards::kLenIndex &&
                 std::find(loopGuards_[h].shapes.begin(), loopGuards_[h].shapes.end(), std::make_pair(p.obj, p.shape)) ==
                     loopGuards_[h].shapes.end()))
                continue;
            if (p.carry != ssa::kNone && (last[d] < blockPos[h].first || last[p.carry] < 0))
                continue;  // (a carried read nothing in the loop uses)
            ssaHoisted_[p.at] = 1;
            loopGuards_[h].props.push_back(p);
            // (Read on the edge in, before its moves: alive from where each block before the loop that leads in starts.)
            for (std::uint32_t pb : hb.preds)
                if (g.blocks[pb].start < hb.start && blockPos[pb].first >= 0)
                    first[d] = std::min(first[d], blockPos[pb].first);
            first[d] = std::min(first[d], blockPos[h].first);
            if (p.carry != ssa::kNone) {
                // Made anew on each way back, as a phi is: alive to its last read, and what is stored to the loop's end.
                slotCarried_[d] = 1;
                last[p.carry] = std::max(last[p.carry], blockPos[lastB].second);
            } else {
                last[d] = std::max(last[d], blockPos[lastB].second);
            }
        }
        // A read taken that is the callee of a Math call made in place: compared with that function on the way in.
        for (std::uint32_t j = hb.start; j < hb.loopEnd; j = ssaLoopNext(h, j)) {
            if (code_->code[j].opcode() != Op::Call || !mathOf_[j])
                continue;
            const std::uint32_t vf = ssaValueBefore(j, code_->code[j].b);
            const std::uint64_t bits = toJSValue(mathOf_[j]).bits;
            for (LoopGuards::Prop& p : loopGuards_[h].props)
                if (g.defBase[p.at] == vf && p.carry == ssa::kNone && sval_[vf].rep == kRepTagged && (p.expect == 0 || p.expect == bits) &&
                    (hoistedIs_[vf] == 0 || hoistedIs_[vf] == bits)) {
                    p.expect = bits;
                    hoistedIs_[vf] = bits;
                }
        }
        // The stores that may be into a slot read on the way in through another value check that they are not: for the
        // objects with such a read that was taken.
        for (const auto& [j, v] : carryAlias)
            for (const LoopGuards::Prop& p : loopGuards_[h].props)
                if (p.obj == v && std::find(guardedObjs.begin(), guardedObjs.end(), v) != guardedObjs.end()) {
                    aliasChecks_.emplace_back(j, v);
                    break;
                }
        // A `new` made in place of a constant constructor: its tests are made on the way in (nothing in the loop changes a
        // shape, a slot or a box).
        for (std::uint32_t j = hb.start; strict && j < hb.loopEnd; j = ssaLoopNext(h, j)) {
            const std::uint32_t jb = j < g.blockOf.size() ? g.blockOf[j] : ssa::kNone;
            if (code_->code[j].opcode() != Op::New || !native_[j] || jb == ssa::kNone || !g.blocks[jb].reached || newKnown_[j])
                continue;
            const std::uint32_t vf = ssaValueBefore(j, code_->code[j].b);
            SsaNew np;
            if (vf == ssa::kNone || !sval_[vf].isConst || !ssaNewPlan(j, &np) || sval_[vf].bits != np.fn.bits)
                continue;
            newKnown_[j] = 1;
            loopGuards_[h].news.push_back(j);
        }
        // A callee test of such a value that leaves the code when it fails: made on the way in, after the read.
        for (std::uint32_t j = hb.start; j < hb.loopEnd && !loopGuards_[h].props.empty(); j = ssaLoopNext(h, j)) {
            const std::uint32_t jb = j < g.blockOf.size() ? g.blockOf[j] : ssa::kNone;
            if (code_->code[j].opcode() != Op::JNotCode || !native_[j] || jb == ssa::kNone || !g.blocks[jb].reached ||
                g.blocks[jb].last != j || g.blocks[jb].succs.size() != 1)
                continue;
            const std::uint32_t vf = ssaValueBefore(j, code_->code[j].a);
            for (const LoopGuards::Prop& p : loopGuards_[h].props)
                if (vf != ssa::kNone && g.defBase[p.at] == vf && sval_[vf].rep == kRepTagged) {
                    codeKnown_[j] = 1;
                    loopGuards_[h].codes.push_back(j);
                    break;
                }
        }
    }
    for (std::uint32_t h = 1; h < nb && ssaOn_ >= 2; ++h) {
        const ssa::Block& hb = g.blocks[h];
        if (!hb.reached || !hb.loopHeader || !guarded(h))
            continue;
        std::uint32_t lastB = h;
        for (std::uint32_t b = h + 1; b < nb && g.blocks[b].start < hb.loopEnd; ++b)
            if (g.blocks[b].reached)
                lastB = b;
        bool clean = true;
        // (Each read of a global in such a loop is its own value, read once on the way in, whatever else the register it
        // is read into holds in the loop.)
        for (std::uint32_t i = hb.start; i < hb.loopEnd && clean; i = ssaLoopNext(h, i)) {
            if (i < g.blockOf.size() && g.blockOf[i] != ssa::kNone && !g.blocks[g.blockOf[i]].reached)
                continue;  // (not in this code: a guard's call the long way, which the guard leaves for)
            const Op op = code_->code[i].opcode();
            // (A read that may call the runtime may run a getter; a store into a variable's box moves the epoch when
            // optimized code takes the variable for a constant, `boxWrite`.)
            if (!native_[i] || op == Op::PutGlobal || op == Op::PutUpval || op == Op::PutBox || ssaColdRead(i))
                clean = false;
        }
        if (!clean)
            continue;
        loopGuards_[h].epoch = true;
        epochLoops_.emplace_back(hb.start, hb.loopEnd);
        for (std::uint32_t i = hb.start; i < hb.loopEnd; i = ssaLoopNext(h, i)) {
            const Ins& in = code_->code[i];
            if (in.opcode() != Op::GetGlobal || ssaHoisted_[i] ||
                g.defBase[i] == ssa::kNone ||
                sval_[g.defBase[i]].isConst || sval_[g.defBase[i]].rep != kRepTagged)
                continue;  // (a global taken for a number is checked where it is read, in the loop)
            const std::uint32_t v = g.defBase[i];
            ssaHoisted_[i] = 1;
            loopGuards_[h].globals.push_back(i);
            for (std::uint32_t pb : hb.preds)  // (read on the edge in, before its moves)
                if (g.blocks[pb].start < hb.start && blockPos[pb].first >= 0)
                    first[v] = std::min(first[v], blockPos[pb].first);
            first[v] = std::min(first[v], blockPos[h].first);
            last[v] = std::max(last[v], blockPos[lastB].second);
            // Elements read or written of it in place: an array, checked once.
            for (std::uint32_t j = hb.start; j < hb.loopEnd; j = ssaLoopNext(h, j)) {
                const Op op = code_->code[j].opcode();
                ElemKind kind;
                if ((op == Op::GetElem || op == Op::PutElem) &&
                    ssaValueBefore(j, op == Op::GetElem ? code_->code[j].b : code_->code[j].a) == v &&
                    ssaElemPlan(j, op == Op::PutElem, &kind) == 1 && ssaElemKinds(j) == elemprof::kArray && !ssaElemMixed(j) &&
                    std::find(loopGuards_[h].arrays.begin(), loopGuards_[h].arrays.end(), v) == loopGuards_[h].arrays.end())
                    loopGuards_[h].arrays.push_back(v);
            }
        }
    }
    // A box an innermost loop writes, kept in `kPromX` through it (`promBox_`): the loop runs nothing but code made here
    // (a cold path reads the box again after its call), writes no other box and no variable of the function, and every
    // value it stores in the box is no cell. One loop of the function.
    promBox_ = ssa::kNone;
    boxProm_.assign(n_, 0);
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    static const bool noProm = std::getenv("SSA_NOPROMBOX") != nullptr;
#else
    constexpr bool noProm = false;
#endif
    for (std::uint32_t h = 1; h < nb && !noProm && promBox_ == ssa::kNone; ++h) {
        const ssa::Block& hb = g.blocks[h];
        const std::uint32_t box = ssaPromCandidate(g, h);
        if (box == ssa::kNone)
            continue;
        std::uint32_t lastB = h;
        for (std::uint32_t b = h + 1; b < nb && g.blocks[b].start < hb.loopEnd; ++b)
            if (g.blocks[b].reached)
                lastB = b;
        // Code made here only; each read of the box a double, each value stored a number.
        bool ok = true, reads = false;
        for (std::uint32_t i = hb.start; i < hb.loopEnd && ok; i = ssaLoopNext(h, i)) {
            if (i < g.blockOf.size() && g.blockOf[i] != ssa::kNone && !g.blocks[g.blockOf[i]].reached)
                continue;
            const Ins& in = code_->code[i];
            const Op op = in.opcode();
            ok = native_[i] && !ssaColdRead(i);
            if (op == Op::PutBox) {
                const std::uint32_t x = ssaValueBefore(i, in.b);
                ok = ok && x != ssa::kNone &&
                     (sval_[x].isConst ? JSValue::raw(sval_[x].bits).isNumber() : sval_[x].rep == kRepF64 || sval_[x].rep == kRepI32);
                boxProm_[i] = 1;
            } else if (op == Op::GetBox && ssaValueBefore(i, in.b) == box) {
                ok = ok && g.defBase[i] != ssa::kNone && sval_[g.defBase[i]].rep == kRepF64;
                boxProm_[i] = 1;
                reads = true;
            }
        }
        if (!ok || !reads || (box < virt_.size() && virt_[box])) {
            boxProm_.assign(n_, 0);
            continue;
        }
        promBox_ = box;
        promHead_ = h;
        promFrom_ = hb.start;
        promTo_ = hb.loopEnd;
        loopGuards_[h].box = box;
        // (Read on the edge in, before its moves; and by the cold paths of the loop.)
        for (std::uint32_t pb : hb.preds)
            if (g.blocks[pb].start < hb.start && blockPos[pb].first >= 0)
                first[box] = std::min(first[box], blockPos[pb].first);
        first[box] = std::min(first[box], blockPos[h].first);
        last[box] = std::max(last[box], blockPos[lastB].second);
    }
    ssaPlanStrings();
    // The miss path of a getter tested on the way into its loop is never run (the test is not made where it stands, and
    // nothing else enters it): what it calls clobbers nothing.
    {
        std::vector<std::int32_t> dead;
        for (std::uint32_t i = 0; i < n_; i = opt::nextOf(*code_, i)) {
            std::uint32_t from, to;
            if (getterKnown_[i] && ssaGetterMiss(i, from, to))
                for (std::uint32_t j = from; j < to; j = opt::nextOf(*code_, j))
                    if (!native_[j] && usePos_[j])
                        dead.push_back(usePos_[j]);
        }
        if (!dead.empty()) {
            std::sort(dead.begin(), dead.end());
            clob.erase(std::remove_if(clob.begin(), clob.end(),
                                      [&](std::int32_t c) { return std::binary_search(dead.begin(), dead.end(), c); }),
                       clob.end());
        }
    }
    // Linear scan, one interval per value; a value across a clobber lives in a slot.
    std::vector<std::uint32_t> order;
    for (std::uint32_t v = 0; v < nv; ++v)
        if (last[v] >= 0)
            order.push_back(v);
    std::sort(order.begin(), order.end(), [&](std::uint32_t x, std::uint32_t y) { return first[x] < first[y]; });
    std::vector<int> gprs, xmms;
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    static const bool noRegs = std::getenv("SSA_NOREGS") != nullptr;
    static const bool noEvict = std::getenv("SSA_NOEVICT") != nullptr;
#else
    static const bool noRegs = false, noEvict = false;
#endif
    if (!noRegs) {
        if (Asm::kExtraGpr >= 7) {
            gprs.push_back(R22);  // taken last: saved where the code is entered (`ssaKeptSave`)
            gprs.push_back(R21);
        }
        if (Asm::kSsaGpr23)
            gprs.push_back(R23);
        for (int r : {int(R20), int(R19), int(R18), int(R17), int(R16), int(R11), int(R10), int(R9), int(R8)})
            if (r < 16 || r < 16 + Asm::kExtraGpr - 2)  // not R21, R22: optimized code elsewhere keeps values there
                gprs.push_back(r);
        for (int x = 2 + 14 + Asm::kExtraXmm; x-- > 2;)
            if (promBox_ == ssa::kNone || x != kPromX)
                xmms.push_back(x);
    }
    struct Active
    {
        std::int32_t end;
        int reg;
        bool x;
        std::uint32_t v;
    };
    std::vector<Active> active;
    std::int32_t slots = 0;
    auto crosses = [&](std::uint32_t v) {
        const auto c = std::upper_bound(clob.begin(), clob.end(), first[v]);
        return c != clob.end() && *c < last[v];
    };
    // R21 and R22 come back from every call and helper as they went in (this code saves them where it is entered, and no
    // other code writes them). The values needed across an instruction that clobbers registers which loops read most
    // (a read counts eight for each loop around it, none outside loops) live in R21 instead of in slots, one at a time;
    // R21 is then for such values only. A function with no such read in a loop gains less than the two registers saved
    // and put back for each run of it. Not R22 too: a callee saves and puts back the two as a pair, so a value in one
    // waits for the value in the other across each call (measured: UniPoker +3.6% with both, -1.4% with one).
    std::vector<std::uint8_t> keptAcross(nv, 0);
    if (!noRegs && Asm::kExtraGpr >= 7 && ssaOn_ >= 2) {
        std::vector<std::uint8_t> depth(nb, 0);
        for (std::uint32_t h = 1; h < nb; ++h)
            if (g.blocks[h].reached && g.blocks[h].loopHeader)
                for (std::uint32_t b = h; b < nb && g.blocks[b].start < g.blocks[h].loopEnd; ++b)
                    if (depth[b] < 3)
                        ++depth[b];
        std::vector<std::pair<std::int32_t, std::uint32_t>> starts;  // (first position, block)
        for (std::uint32_t b = 1; b < nb; ++b)
            if (blockPos[b].first >= 0)
                starts.emplace_back(blockPos[b].first, b);
        auto weightAt = [&](std::int32_t p) {
            auto it = std::upper_bound(starts.begin(), starts.end(), std::make_pair(p, ~0u));
            const std::uint32_t b = it == starts.begin() ? 0 : std::prev(it)->second;
            return depth[b] ? std::int64_t(1) << (3 * depth[b]) : 0;
        };
        std::vector<std::pair<std::int64_t, std::uint32_t>> cands;
        for (std::uint32_t v : order) {
            if (sval_[v].rep == kRepF64 || !crosses(v))
                continue;
            std::int64_t w = weightAt(first[v]);
            for (std::int32_t p : uses[v])
                w += weightAt(p);
            if (w)
                cands.emplace_back(w, v);
        }
        std::sort(cands.begin(), cands.end(), [](const auto& a, const auto& b) { return a.first > b.first || (a.first == b.first && a.second < b.second); });
        std::vector<std::pair<std::int32_t, std::int32_t>> taken;
        for (const auto& [w, v] : cands) {
            bool free = true;
            for (const auto& [from, to] : taken)
                free = free && (last[v] < from || first[v] > to);
            if (!free)
                continue;
            taken.emplace_back(first[v], last[v]);
            keptAcross[v] = 1;
            sval_[v].reg = std::int8_t(R21);
        }
        if (!taken.empty())
            gprs.erase(std::remove(gprs.begin(), gprs.end(), int(R21)), gprs.end());
    }
    // The value a back edge gives a phi takes the phi's register when the phi is needed no more where that value is made
    // (`i = i + 1`, `s += x`): no move on the way round the loop. Between the two, the register goes to a value that is
    // done before the phi's next value is made, or to one that finds no other.
    std::vector<std::uint32_t> phiOf(nv, ssa::kNone), backOf(nv, ssa::kNone);
    for (std::uint32_t h = 1; h < nb && !noRegs; ++h) {
        const ssa::Block& hb = g.blocks[h];
        if (!hb.reached || !hb.loopHeader)
            continue;
        for (std::uint32_t p : hb.phis)
            for (std::size_t q = 0; q < hb.preds.size() && last[p] >= 0 && backOf[p] == ssa::kNone; ++q) {
                const std::uint32_t w = g.values[p].in[q];
                if (hb.preds[q] >= h && w != ssa::kNone && w != p && !sval_[w].isConst && last[w] >= 0 && first[w] > last[p] &&
                    sval_[w].rep == sval_[p].rep && phiOf[w] == ssa::kNone) {
                    phiOf[w] = p;
                    backOf[p] = w;
                }
            }
        // (Likewise what a carried read takes on the way back, `LoopGuards::Prop::carry`.)
        for (const LoopGuards::Prop& c : loopGuards_[h].props) {
            const std::uint32_t p = g.defBase[c.at], w = c.carry;
            if (w != ssa::kNone && last[p] >= 0 && last[w] >= 0 && first[w] > last[p] && sval_[w].rep == sval_[p].rep &&
                phiOf[w] == ssa::kNone && backOf[p] == ssa::kNone) {
                phiOf[w] = p;
                backOf[p] = w;
            }
        }
    }
    // The first position of the innermost loop around a position (-1 outside loops).
    std::vector<std::pair<std::int32_t, std::uint32_t>> blockStarts;  // (first position, block)
    for (std::uint32_t b = 1; b < nb; ++b)
        if (blockPos[b].first >= 0)
            blockStarts.emplace_back(blockPos[b].first, b);
    std::sort(blockStarts.begin(), blockStarts.end());
    auto loopStartOf = [&](std::int32_t p) -> std::int32_t {
        auto it = std::upper_bound(blockStarts.begin(), blockStarts.end(), std::make_pair(p, ~0u));
        if (it == blockStarts.begin())
            return -1;
        const std::uint32_t b = std::prev(it)->second;
        for (std::uint32_t h = b + 1; h-- > 1;)
            if (g.blocks[h].reached && g.blocks[h].loopHeader && g.blocks[b].start < g.blocks[h].loopEnd)
                return blockPos[h].first;
        return -1;
    };
    struct Wanted
    {
        int reg;
        bool x;
        std::uint32_t by;
    };
    std::vector<Wanted> wanted;
    for (std::uint32_t v : order) {
        for (std::size_t a = 0; a < active.size();) {
            if (active[a].end < first[v]) {
                (active[a].x ? xmms : gprs).push_back(active[a].reg);
                if (backOf[active[a].v] != ssa::kNone)
                    wanted.push_back(Wanted{active[a].reg, active[a].x, backOf[active[a].v]});
                active[a] = active.back();
                active.pop_back();
            } else {
                ++a;
            }
        }
        for (std::size_t k = 0; k < wanted.size();) {
            if (first[wanted[k].by] < first[v]) {
                wanted[k] = wanted.back();
                wanted.pop_back();
            } else {
                ++k;
            }
        }
        if (keptAcross[v])
            continue;
        const bool cross = crosses(v);
        const bool x = sval_[v].rep == kRepF64;
        std::vector<int>& pool = x ? xmms : gprs;
        if (!cross && !pool.empty()) {
            // The phi's register for the phi's next value; else the last one let go of that no such value waits for
            // (one that is made after this value is done waits long enough).
            std::size_t at = pool.size();
            if (phiOf[v] != ssa::kNone && sval_[phiOf[v]].reg >= 0)
                for (std::size_t k = 0; k < pool.size(); ++k)
                    if (pool[k] == sval_[phiOf[v]].reg)
                        at = k;
            for (std::size_t k = pool.size(); at == pool.size() && k-- > 0;) {
                bool waits = false;
                for (const Wanted& w : wanted)
                    waits = waits || (w.x == x && w.reg == pool[k] && w.by != v && first[w.by] <= last[v]);
                if (!waits)
                    at = k;
            }
            if (at == pool.size())
                at = pool.size() - 1;
            sval_[v].reg = std::int8_t(pool[at]);
            pool.erase(pool.begin() + std::ptrdiff_t(at));
            active.push_back(Active{last[v], sval_[v].reg, x, v});
        } else if (!cross && !noRegs && !noEvict) {
            // No register free: the value of this kind that is needed longest gives up its own, when that is longer than
            // this one is (a short value in a slot costs a store and a load; a long one, a load where it is read).
            std::size_t far = active.size();
            for (std::size_t a = 0; a < active.size(); ++a)
                if (active[a].x == x && active[a].end > last[v] && (far == active.size() || active[a].end > active[far].end))
                    far = a;
            // None longer: one made before the loop this value is made in, needed as long, gives way to it (the loop's
            // value, `a = a.add(b)`, then goes round in a register; the other is loaded where it is read, off the chain).
            if (far == active.size()) {
                const std::int32_t hs = loopStartOf(first[v]);
                for (std::size_t a = 0; a < active.size() && hs >= 0; ++a)
                    if (active[a].x == x && active[a].end >= last[v] && first[active[a].v] < hs && !keptAcross[active[a].v] &&
                        backOf[active[a].v] == ssa::kNone && (far == active.size() || first[active[a].v] < first[active[far].v]))
                        far = a;
            }
            if (far < active.size()) {
                const std::uint32_t w = active[far].v;
                sval_[v].reg = std::int8_t(active[far].reg);
                sval_[w].reg = -1;
                sval_[w].slot = slots++;
                active[far] = Active{last[v], sval_[v].reg, x, v};
            } else {
                sval_[v].slot = slots++;
            }
        } else {
            sval_[v].slot = slots++;
        }
    }
    firstPos_ = first;
    lastPos_ = last;
    if (slots > 2048) {
        ssaWhy_ = "slots";
        return false;
    }
    usesKept_ = false;
    for (std::uint32_t v = 0; v < nv && !usesKept_; ++v)
        usesKept_ = sval_[v].rep != kRepF64 && (sval_[v].reg == R21 || sval_[v].reg == R22);
    if (usesKept_) {
        keptSlot_ = slots;
        slots += 2;
    }
    spill_ = std::int32_t((8 * slots + 15) & ~15);
    // Loops that clobber no register: values from before them that live in slots, read inside, get a register for the
    // loop, loaded where it is entered (values never change, so the slot stays right and nothing is written back).
    loopCache_.assign(nb, {});
    ssaLoopNums_.assign(nb, {});
    loopLast_.assign(nb, 0);
    std::int32_t cachedUntil = -1;
    for (std::uint32_t h = 1; h < nb && !noRegs; ++h) {
        const ssa::Block& hb = g.blocks[h];
        if (!hb.reached || !hb.loopHeader || blockPos[h].first <= cachedUntil)
            continue;
        std::uint32_t lastB = h;
        for (std::uint32_t b = h + 1; b < nb && g.blocks[b].start < hb.loopEnd; ++b)
            if (g.blocks[b].reached)
                lastB = b;
        const std::int32_t from = blockPos[h].first, to = blockPos[lastB].second;
        // Clean, and entered at its head only.
        const auto c = std::lower_bound(clob.begin(), clob.end(), from);
        if (c != clob.end() && *c <= to)
            continue;
        bool closed = true;
        for (std::uint32_t b = h + 1; b <= lastB && closed; ++b)
            if (g.blocks[b].reached)
                for (std::uint32_t p : g.blocks[b].preds)
                    closed = closed && p >= h && p <= lastB;
        if (!closed)
            continue;
        std::vector<std::uint8_t> busy(64, 0);  // registers some value has inside the loop (gprs 0..31, xmms 32..)
        for (std::uint32_t v = 0; v < nv; ++v)
            if (sval_[v].reg >= 0 && last[v] >= from && first[v] <= to)
                busy[(sval_[v].rep == kRepF64 ? 32 : 0) + sval_[v].reg] = 1;
        std::vector<int> freeG, freeX;
        for (int r : {int(R8), int(R9), int(R10), int(R11), int(R16), int(R17), int(R18), int(R19), int(R20)})
            if ((r < 16 || r < 16 + Asm::kExtraGpr - 2) && !busy[r])
                freeG.push_back(r);
        if (Asm::kSsaGpr23 && !busy[R23])
            freeG.push_back(R23);
        if (usesKept_)
            for (int r : {int(R21), int(R22)})
                if (!busy[r])
                    freeG.push_back(r);
        for (int x = 2; x < 2 + 14 + Asm::kExtraXmm; ++x)
            if (!busy[32 + x] && (promBox_ == ssa::kNone || x != kPromX))
                freeX.push_back(x);
        std::vector<std::pair<std::size_t, std::uint32_t>> cands;  // (reads inside, value)
        for (std::uint32_t v = 0; v < nv; ++v) {
            if (sval_[v].slot < 0 || sval_[v].isConst || first[v] >= from || last[v] < from || slotCarried_[v])
                continue;  // (a carried value changes on each way back: its slot is written, `ssaEdgeMoves`)
            std::size_t n = 0;
            for (std::int32_t u : uses[v])
                n += u >= from && u <= to ? 1 : 0;
            if (n)
                cands.emplace_back(n, v);
        }
        std::sort(cands.begin(), cands.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
        for (const auto& [n, v] : cands) {
            std::vector<int>& pool = sval_[v].rep == kRepF64 ? freeX : freeG;
            if (pool.empty())
                continue;
            loopCache_[h].emplace_back(v, pool.back());
            pool.pop_back();
        }
        for (std::uint32_t v : loopGuards_[h].nums)
            if (!freeX.empty() && hasLoc(v) && first[v] < from && last[v] >= from) {
                ssaLoopNums_[h].emplace_back(v, freeX.back());
                freeX.pop_back();
            }
        if (!loopCache_[h].empty() || !ssaLoopNums_[h].empty()) {
            loopLast_[h] = lastB;
            cachedUntil = to;
        }
    }
    for (std::uint32_t h = 1; h < nb; ++h) {
        loopGuards_[h].nums.clear();  // (checked only when unboxed)
        for (const auto& [v, x] : ssaLoopNums_[h])
            loopGuards_[h].nums.push_back(v);
    }
    keeps_.clear();
    blockEnd_.assign(nb, 0);
    for (std::uint32_t b = 1; b < nb; ++b)
        blockEnd_[b] = blockPos[b].second;
    if (!noRegs)
        ssaPlanKeeps(g, first, last, clob, blockPos, uses);
    return true;
}

void Baseline::ssaPlanKeeps(const ssa::Graph& g, const std::vector<std::int32_t>& first, const std::vector<std::int32_t>& last,
                            const std::vector<std::int32_t>& clob,
                            const std::vector<std::pair<std::int32_t, std::int32_t>>& blockPos,
                            const std::vector<std::vector<std::int32_t>>& uses)
{
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    static const bool none = std::getenv("SSA_NOKEEP") != nullptr;
    if (none)
        return;
#endif
    const std::uint32_t nb = std::uint32_t(g.blocks.size()), nv = std::uint32_t(g.values.size());
    // Where each register is taken: by values, and by loops that keep values of slots in it.
    std::vector<std::vector<std::pair<std::int32_t, std::int32_t>>> busy(64);  // gprs 0..31, xmms 32..
    for (std::uint32_t v = 0; v < nv; ++v)
        if (sval_[v].reg >= 0 && last[v] >= 0)
            busy[std::size_t((sval_[v].rep == kRepF64 ? 32 : 0) + sval_[v].reg)].emplace_back(first[v], last[v]);
    std::vector<std::vector<std::pair<std::int32_t, std::int32_t>>> cachedAt(nv);
    for (std::uint32_t h = 1; h < nb; ++h)
        for (const auto& [v, r] : loopCache_[h]) {
            const std::pair<std::int32_t, std::int32_t> range{blockPos[h].first, blockPos[loopLast_[h]].second};
            busy[std::size_t((sval_[v].rep == kRepF64 ? 32 : 0) + r)].push_back(range);
            cachedAt[v].push_back(range);
        }
    for (std::uint32_t h = 1; h < nb; ++h)
        for (const auto& [v, x] : ssaLoopNums_[h])
            busy[std::size_t(32 + x)].emplace_back(blockPos[h].first, blockPos[loopLast_[h]].second);
    for (auto& b : busy)
        std::sort(b.begin(), b.end());
    // Reads, with those of the phis a block's way out writes; each block's loops (its weight).
    std::vector<std::vector<std::int32_t>> reads = uses;
    std::vector<std::pair<std::int32_t, std::uint32_t>> starts;  // (position, block)
    std::vector<std::uint8_t> depth(nb, 0);
    for (std::uint32_t b = 1; b < nb; ++b) {
        const ssa::Block& bl = g.blocks[b];
        if (!bl.reached)
            continue;
        starts.emplace_back(blockPos[b].first, b);
        for (std::uint32_t s : bl.succs)
            for (std::size_t q = 0; q < g.blocks[s].preds.size(); ++q)
                if (g.blocks[s].preds[q] == b)
                    for (std::uint32_t p : g.blocks[s].phis) {
                        const std::uint32_t in = g.values[p].in[q];
                        if (in != p && in != ssa::kNone && last[p] >= 0 && (reads[in].empty() || reads[in].back() != blockPos[b].second))
                            reads[in].push_back(blockPos[b].second);
                    }
        if (bl.loopHeader)
            for (std::uint32_t q = b; q < nb && g.blocks[q].start < bl.loopEnd; ++q)
                depth[q] = std::uint8_t(std::min(depth[q] + 1, 4));
    }
    // (The reads of a property read made on the way into its loop are made there: none where the read stands.)
    {
        std::vector<std::int32_t> hoisted;
        for (std::uint32_t i = 0; i < n_; ++i)
            if (ssaHoisted_[i] && usePos_[i] >= 0)
                hoisted.push_back(usePos_[i]);
        if (!hoisted.empty()) {
            std::sort(hoisted.begin(), hoisted.end());
            for (auto& rv : reads)
                rv.erase(std::remove_if(rv.begin(), rv.end(),
                                        [&](std::int32_t at) { return std::binary_search(hoisted.begin(), hoisted.end(), at); }),
                         rv.end());
        }
    }
    struct Want
    {
        Keep k;
        std::vector<std::int32_t> reads;
        double weight;
    };
    std::vector<Want> wants;
    for (std::uint32_t v = 0; v < nv; ++v) {
        if (sval_[v].slot < 0 || sval_[v].isConst || sval_[v].reg >= 0 || reads[v].empty())
            continue;
        std::sort(reads[v].begin(), reads[v].end());
        const ssa::Value& sv = g.values[v];
        std::vector<std::int32_t> run;  // positions; the first is the definition's when `def`
        bool def = false;
        std::int32_t runEnd = -1, runClob = -1;
        std::uint32_t runBlock = 0;
        auto close = [&]() {
            if (run.size() >= 2) {
                Want w{Keep{v, run.front(), run.back(), def, -1}, run, 0};
                wants.push_back(std::move(w));
            }
            run.clear();
            def = false;
        };
        auto open = [&](std::int32_t at) {
            const auto s = std::upper_bound(starts.begin(), starts.end(), std::pair<std::int32_t, std::uint32_t>(at, ~0u)) - 1;
            runBlock = s->second;
            runEnd = blockPos[runBlock].second;
            const auto c = std::lower_bound(clob.begin(), clob.end(), at);
            runClob = c == clob.end() ? INT32_MAX : *c;
        };
        if (sv.kind == ssa::Value::Def && usePos_[sv.at] > 0 && !ssaHoisted_[sv.at]) {
            const std::int32_t at = usePos_[sv.at] + 1;
            run.push_back(at);
            def = true;
            open(at);
        }
        for (std::int32_t at : reads[v]) {
            if (!run.empty() && (at > runEnd || at > runClob || at < run.back()))
                close();
            bool cached = false;
            for (const auto& [a, z] : cachedAt[v])
                cached = cached || (at >= a && at <= z);
            if (cached) {
                close();
                continue;
            }
            if (run.empty())
                open(at);
            if (run.empty() || run.back() != at)
                run.push_back(at);
        }
        close();
    }
    auto weigh = [&](Want& w) {
        const auto s = std::upper_bound(starts.begin(), starts.end(), std::pair<std::int32_t, std::uint32_t>(w.k.from, ~0u)) - 1;
        w.weight = double(w.reads.size() - 1) * double(1u << (3 * depth[s->second])) / double(w.k.to - w.k.from + 4);
    };
    for (Want& w : wants)
        weigh(w);
    std::stable_sort(wants.begin(), wants.end(), [](const Want& a, const Want& b) { return a.weight > b.weight; });
    std::vector<int> gprs, xmms;
    for (int r : {int(R8), int(R9), int(R10), int(R11), int(R16), int(R17), int(R18), int(R19), int(R20)})
        if (r < 16 || r < 16 + Asm::kExtraGpr - 2)
            gprs.push_back(r);
    if (Asm::kSsaGpr23)
        gprs.push_back(R23);
    if (usesKept_) {
        gprs.push_back(R21);
        gprs.push_back(R22);
    }
    for (int x = 2; x < 2 + 14 + Asm::kExtraXmm; ++x)
        if (promBox_ == ssa::kNone || x != kPromX)
            xmms.push_back(32 + x);
    for (Want& w : wants) {
        const bool f64 = sval_[w.k.v].rep == kRepF64;
        while (w.reads.size() >= 2) {
            const std::int32_t from = w.reads.front(), to = w.reads.back();
            int best = -1;
            std::int32_t bestGap = INT32_MAX;
            for (int r : f64 ? xmms : gprs) {
                const auto& b = busy[std::size_t(r)];
                auto it = std::lower_bound(b.begin(), b.end(), std::pair<std::int32_t, std::int32_t>(from, INT32_MIN));
                if (it != b.end() && it->first <= to)
                    continue;
                // (Values of one register follow each other: the one before it decides.)
                bool clear = true;
                std::int32_t before = -1;
                for (auto p = it; p != b.begin();) {
                    --p;
                    before = std::max(before, p->second);
                    if (p->second >= from) {
                        clear = false;
                        break;
                    }
                    if (it - p > 2)
                        break;
                }
                if (!clear)
                    continue;
                const std::int32_t gap = (it == b.end() ? INT32_MAX / 2 : it->first) - before;
                if (gap < bestGap) {
                    bestGap = gap;
                    best = r;
                }
            }
            if (best >= 0) {
                auto& b = busy[std::size_t(best)];
                b.insert(std::lower_bound(b.begin(), b.end(), std::pair<std::int32_t, std::int32_t>(from, to)), {from, to});
                w.k.from = from;
                w.k.to = to;
                w.k.reg = best & 31;
                keeps_.push_back(w.k);
                break;
            }
            w.reads.pop_back();  // shorter, then
        }
    }
    std::sort(keeps_.begin(), keeps_.end(), [](const Keep& a, const Keep& b) { return a.from < b.from; });
}

/// The registers kept for reads before `pos` only are others'.
void Baseline::ssaKeepsDrop(std::int32_t pos)
{
    for (std::size_t k = 0; k < keepOn_.size();) {
        if (keeps_[keepOn_[k]].to < pos) {
            sval_[keeps_[keepOn_[k]].v].reg = -1;
            keepOn_[k] = keepOn_.back();
            keepOn_.pop_back();
        } else {
            ++k;
        }
    }
}

/// Before the instruction whose operands are read at `pos`: registers no longer kept, and those kept from here on.
void Baseline::ssaKeepsAt(std::int32_t pos)
{
    ssaKeepsDrop(pos);
    for (; keepNext_ < keeps_.size() && keeps_[keepNext_].from <= pos + 1; ++keepNext_) {
        const Keep& k = keeps_[keepNext_];
        if (k.from != (k.def ? pos + 1 : pos))
            continue;
        if (!k.def) {
            if (sval_[k.v].rep == kRepF64)
                a_.movsdLoad(k.reg, slotOf(k.v));
            else if (sval_[k.v].rep == kRepI32)
                a_.mov32(Reg(k.reg), slotOf(k.v));
            else
                a_.mov(Reg(k.reg), slotOf(k.v));
        }
        sval_[k.v].reg = std::int8_t(k.reg);
        keepOn_.push_back(keepNext_);
    }
}

/// After the instruction whose results are there at `pos`: they go to their slots too.
void Baseline::ssaKeepsDefined(std::int32_t pos)
{
    for (std::size_t n : keepOn_) {
        const Keep& k = keeps_[n];
        if (!k.def || k.from != pos)
            continue;
        if (sval_[k.v].rep == kRepF64)
            a_.movsdStore(slotOf(k.v), k.reg);
        else if (sval_[k.v].rep == kRepI32)
            a_.mov32(slotOf(k.v), Reg(k.reg));
        else
            a_.mov(slotOf(k.v), Reg(k.reg));
    }
}

void Baseline::ssaKeepsEnd()
{
    for (std::size_t n : keepOn_)
        sval_[keeps_[n].v].reg = -1;
    keepOn_.clear();
}

/// Load the registers loop `h` keeps values in from their slots (on a way into it from outside).
void Baseline::ssaLoadLoopCache(std::uint32_t h, Label* bad)
{
    for (const auto& [v, r] : loopCache_[h]) {
        if (sval_[v].rep == kRepF64)
            a_.movsdLoad(r, mem(RSP, moveRoom_ + 8 + 8 * sval_[v].slot));
        else
            a_.mov(Reg(r), mem(RSP, moveRoom_ + 8 + 8 * sval_[v].slot));
    }
    // The boxed numbers the loop reads as doubles (`LoopGuards::nums`), from where each lives outside the loop. `bad`: not
    // checked yet to be numbers (a way in that did not pass the loop's own checks).
    for (const auto& [v, x] : ssaLoopNums_[h]) {
        if (sval_[v].slot >= 0)
            a_.mov(RAX, mem(RSP, moveRoom_ + 8 + 8 * sval_[v].slot));
        else
            a_.mov(RAX, Reg(sval_[v].reg));
        unboxDouble(x, RAX, RDX, bad);
    }
}

/// The registers that hold values live here (before or after the instruction being emitted): a gpr as its number, an
/// xmm as 100 plus its number.
std::vector<int> Baseline::ssaLiveRegs() const
{
    std::vector<int> out;
    for (unsigned r = 0; r < code_->nregs; ++r) {
        if (!(ssa::bitTest(liveBefore_, r) || ssa::bitTest(curLiveAfter_, r)))
            continue;
        const std::uint32_t v = name_[r];
        if (v == ssa::kNone || sval_[v].isConst || sval_[v].reg < 0)
            continue;
        out.push_back(sval_[v].rep == kRepF64 ? 100 + sval_[v].reg : sval_[v].reg);
    }
    // A value kept for a later read of what it was read from (`ssaLoadElim`) is in no register's name meanwhile.
    for (std::uint32_t v = 0; v < firstPos_.size(); ++v)
        if (sval_[v].reg >= 0 && !sval_[v].isConst && firstPos_[v] <= usePos_[curIns_] && lastPos_[v] > usePos_[curIns_])
            out.push_back(sval_[v].rep == kRepF64 ? 100 + sval_[v].reg : sval_[v].reg);
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    for (const auto& [v, x] : numOn_)
        if (std::find(out.begin(), out.end(), 100 + x) == out.end())
            out.push_back(100 + x);
    return out;
}

std::int32_t Baseline::ssaSaveRegs(const std::vector<int>& regsIn)
{
    std::vector<int> withProm;
    const std::vector<int>& regs = promBox_ != ssa::kNone ? (withProm = regsIn, withProm.push_back(100 + kPromX), withProm) : regsIn;
    if (regs.empty())
        return 0;
    const std::int32_t room = std::int32_t((8 * regs.size() + 15) & ~std::size_t(15));
    a_.aluI(5, RSP, room);
    for (std::size_t k = 0; k < regs.size(); ++k) {
        if (regs[k] >= 100)
            a_.movsdStore(mem(RSP, std::int32_t(8 * k)), regs[k] - 100);
        else
            a_.mov(mem(RSP, std::int32_t(8 * k)), Reg(regs[k]));
    }
    return room;
}

void Baseline::ssaRestoreRegs(const std::vector<int>& regsIn)
{
    std::vector<int> withProm;
    const std::vector<int>& regs = promBox_ != ssa::kNone ? (withProm = regsIn, withProm.push_back(100 + kPromX), withProm) : regsIn;
    if (regs.empty())
        return;
    const std::int32_t room = std::int32_t((8 * regs.size() + 15) & ~std::size_t(15));
    for (std::size_t k = 0; k < regs.size(); ++k) {
        if (regs[k] >= 100)
            a_.movsdLoad(regs[k] - 100, mem(RSP, std::int32_t(8 * k)));
        else
            a_.mov(Reg(regs[k]), mem(RSP, std::int32_t(8 * k)));
    }
    a_.aluI(0, RSP, room);
}

void Baseline::ssaSaveRegs()
{
    const int gprs = 4 + Asm::kExtraGpr + (Asm::kSsaGpr23 ? 1 : 0), xmms = 14 + Asm::kExtraXmm;  // (R23 follows R22)
    const std::int32_t room = std::int32_t((8 * (gprs + xmms) + 15) & ~15);
    a_.aluI(5, RSP, room);
    for (int k = 0; k < gprs; ++k)
        a_.mov(mem(RSP, 8 * k), Reg(k < 4 ? R8 + k : 16 + (k - 4)));
    for (int k = 0; k < xmms; ++k)
        a_.movsdStore(mem(RSP, 8 * (gprs + k)), 2 + k);
}

void Baseline::ssaRestoreRegs()
{
    const int gprs = 4 + Asm::kExtraGpr + (Asm::kSsaGpr23 ? 1 : 0), xmms = 14 + Asm::kExtraXmm;  // (R23 follows R22)
    const std::int32_t room = std::int32_t((8 * (gprs + xmms) + 15) & ~15);
    for (int k = 0; k < gprs; ++k)
        a_.mov(Reg(k < 4 ? R8 + k : 16 + (k - 4)), mem(RSP, 8 * k));
    for (int k = 0; k < xmms; ++k)
        a_.movsdLoad(2 + k, mem(RSP, 8 * (gprs + k)));
    a_.aluI(0, RSP, room);
}

bool Baseline::ssaGetGlobal(std::uint32_t i)
{
    // A data property the global object has now stays where it is until something deletes it or changes its attributes,
    // which the epoch counts. The value read is the global object's: borrowed.
    const Ins& in = code_->code[i];
    if (sval_[ssa_->defBase[i]].isConst) {
        ssaEpochCheck(i);
        name_[in.a] = ssa_->defBase[i];
        return true;
    }
    if (!ssaGlobalFast(i))
        return false;
    if (ssaHoisted_[i]) {
        name_[in.a] = ssa_->defBase[i];  // read on the way into the loop
        return true;
    }
    Label& bad = ssaExit(i);
    ssaGlobalRead(i, bad);
    ssaDef(i, 0);
    return true;
}

void Baseline::ssaGlobalRead(std::uint32_t i, Label& bad)
{
    JSObject* g = vm_.global;
    std::uint8_t attrs = 0;
    JSValue* slot = vm_.globalVar(*code_, code_->atoms[code_->code[i].b], &attrs);
    if (!slot || (attrs & attr::kAccessor)) {
        a_.jmp(bad);  // (nothing to read at an index of its own)
        return;
    }
    JSValue* inlineBase = g->inl();
    const std::uint32_t index = slot >= inlineBase && slot < inlineBase + g->h.aux ? std::uint32_t(slot - inlineBase)
                                                                                 : std::uint32_t(slot - g->slots) + g->h.aux;
    ssaEpochSite(bad);
    globalSlot(index);
    a_.mov(RAX, mem(RDX, 0));
}

/// `==`, `!=`, `===`, `!==` into a boolean, where they compare bits: against null or undefined (loose), against a constant
/// that is no number and no cell, two int32s, two objects; anything else leaves.
/// `typeof x` against a constant string: the result is always one of the VM's names (`VM::typeofName`, kept for its life),
/// so the test is one of bits. False when the operands are not such a pair; `*bits` is that name (0, which no value is: the
/// constant is none of them).
bool Baseline::ssaTypeofConst(std::uint32_t va, std::uint32_t vb, std::uint32_t* v, std::uint64_t* bits)
{
    auto isTypeof = [&](std::uint32_t x) {
        const ssa::Value& sv = ssa_->values[x];
        return !sval_[x].isConst && sv.kind == ssa::Value::Def && code_->code[sv.at].opcode() == Op::TypeOf;
    };
    auto constString = [&](std::uint32_t x) { return sval_[x].isConst && isString(JSValue::raw(sval_[x].bits)); };
    std::uint32_t k;
    if (isTypeof(va) && constString(vb)) {
        *v = va;
        k = vb;
    } else if (isTypeof(vb) && constString(va)) {
        *v = vb;
        k = va;
    } else {
        return false;
    }
    *bits = 0;
    const StringView text = asString(JSValue::raw(sval_[k].bits))->text();
    for (unsigned w = 0; w < 8 && !*bits; ++w) {
        const JSValue n = vm_.typeofName(w);
        if (asString(n)->text() == text)
            *bits = n.bits;
        vm::release(n);
    }
    return true;
}

/// The jump that tests the boolean compare `i` makes, when nothing else can see that boolean: `JTrue` or `JFalse` ends the
/// block of `i`, only moves and constants (which make no code) stand between, and no register that holds the boolean is
/// live after the jump. `~0u` otherwise.
std::uint32_t Baseline::ssaFusedJump(std::uint32_t i) const
{
    const ssa::Block& bl = ssa_->blocks[ssa_->blockOf[i]];
    std::vector<std::uint16_t> holds{code_->code[i].a};
    auto drop = [&](std::uint16_t r) { holds.erase(std::remove(holds.begin(), holds.end(), r), holds.end()); };
    for (std::uint32_t j = opt::nextOf(*code_, i); j < bl.end; j = opt::nextOf(*code_, j)) {
        const Ins& in = code_->code[j];
        switch (in.opcode()) {
        case Op::Nop:
            break;
        case Op::Mov: {
            const bool from = std::find(holds.begin(), holds.end(), in.b) != holds.end();
            drop(in.a);
            if (from)
                holds.push_back(in.a);
            break;
        }
        case Op::LoadUndef: case Op::LoadNull: case Op::LoadTrue: case Op::LoadFalse: case Op::LoadInt: case Op::LoadK:
            drop(in.a);
            break;
        case Op::JTrue: case Op::JFalse:
            if (j != bl.last || !native_[j] || std::find(holds.begin(), holds.end(), in.a) == holds.end())
                return ~0u;
            for (std::uint16_t r : holds)
                if (ssa::bitTest(bl.liveOut, r))
                    return ~0u;
            return j;
        default:
            return ~0u;
        }
    }
    return ~0u;
}

bool Baseline::ssaEquals(std::uint32_t i)
{
    const Ins& in = code_->code[i];
    const Op op = in.opcode();
    const std::uint32_t va = name_[in.b], vb = name_[in.c];
    const bool eq = op == Op::Eq || op == Op::StrictEq;
    const bool loose = op == Op::Eq || op == Op::Ne;
    const bool failed = i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed);
    auto plainConst = [&](std::uint32_t v) {
        if (!sval_[v].isConst)
            return false;
        const JSValue k = JSValue::raw(sval_[v].bits);
        return !k.isNumber() && !k.isCell();
    };
    const bool pa = plainConst(va), pb = plainConst(vb);
    const std::uint32_t jump = ssaFusedJump(i);
    auto finish = [&](Cond c) {
        if (jump != ~0u) {
            // No boolean is made: the jump takes the flags.
            fusedAt_ = jump;
            fusedCond_ = c;
            name_[in.a] = ssa_->defBase[i];
            return;
        }
        a_.setccZx(c, RAX);
        a_.aluI32(1, RAX, std::int32_t(kFalse));
        ssaDef(i, kVBool | kVNotCell);
    };
    if (i < subEqBy_.size() && subEqBy_[i]) {
        // The call before answered whether the range it would have made is this constant (`ssaSubEq`).
        a_.cmpI(valueReg(ssa_->defBase[subEqBy_[i] - 1]), std::int32_t(kTrue));
        finish(eq ? CE : CNE);
        return true;
    }
    if (bool same; ssaConstStrings(va, vb, &same)) {
        // Known now: flags that say equal, and the condition that reads them as the answer.
        a_.cmp(RAX, RAX);
        finish(same == eq ? CE : CNE);
        return true;
    }
    if (loose && (pa || pb)) {
        const JSValue k = JSValue::raw(sval_[pa ? va : vb].bits);
        if (!k.isNullish())
            return false;
        loadValue(pa ? vb : va, RAX);
        a_.aluI(4, RAX, -9);
        a_.cmpI(RAX, std::int32_t(kNull));
        finish(eq ? CE : CNE);
        return true;
    }
    auto int32 = [&](std::uint32_t v) { return intConst(v) || (known(v, kVInt) && !sval_[v].isConst && sval_[v].rep != kRepF64); };
    if (int32(va) && int32(vb) && !(intConst(va) && intConst(vb))) {
        // Two int32s: compared as such, not boxed first.
        const bool kb = intConst(vb);
        const Reg x = i32Reg(kb ? va : vb, RAX, nullptr);
        if (intConst(kb ? vb : va))
            a_.aluI32(7, x, JSValue::raw(sval_[kb ? vb : va].bits).asInt32());
        else
            a_.alu32(7, x, i32Reg(va, RCX, nullptr));
        finish(eq ? CE : CNE);
        return true;
    }
    if (pa || pb || (known(va, kVInt) && known(vb, kVInt))) {
        loadValue(va, RAX);
        loadValue(vb, RCX);
        a_.cmp(RAX, RCX);
        finish(eq ? CE : CNE);
        return true;
    }
    std::uint32_t vt;
    std::uint64_t name;
    if (ssaTypeofConst(va, vb, &vt, &name)) {
        loadValue(vt, RAX);
        a_.movImm(RCX, name);
        a_.cmp(RAX, RCX);
        finish(eq ? CE : CNE);
        return true;
    }
    if (failed && loose)
        return false;
    Label& bad = ssaExit(i);
    if (loose && !ssa_->held(i).empty()) {
        std::vector<unsigned> regs;
        ssaAddHeld(i, regs);
        ssaSync(std::move(regs), liveBefore_, std::vector<std::uint8_t>(code_->nregs, 0));
        if (ssaFailed_)
            return true;
    }
    Label same, differ, done;
    const bool ka = intConst(va), kb = intConst(vb);
    if (ka || kb) {
        ssaEqualsInt(i, valueReg(ka ? vb : va), JSValue::raw(sval_[ka ? va : vb].bits).asInt32(), loose, bad, same, differ);
    } else if (!loose && (ssaStringConst(va) || ssaStringConst(vb))) {
        const bool second = ssaStringConst(vb);
        loadValue(second ? va : vb, RAX);
        ssaEqualsString(i, JSValue::raw(sval_[second ? vb : va].bits), same, differ, second ? va : vb);
    } else {
        loadValue(va, RAX);
        loadValue(vb, RCX);
        ssaEqualsCore(i, loose, bad, same, differ);
    }
    a_.bind(same);
    a_.movImm(RAX, 1);
    a_.jmp(done);
    a_.bind(differ);
    a_.movImm(RAX, 0);
    a_.bind(done);
    a_.test32(RAX, RAX);
    finish(eq ? CNE : CE);
    return true;
}

/// A return: the result in its slot, then the baseline's way out, told which slots may hold something to clear.
void Baseline::ssaRet(std::uint32_t i)
{
    const Ins& in = code_->code[i];
    const unsigned nregs = code_->nregs;
    // The result into rax with one count for the caller: the count of a slot this frame clears on its way out that holds
    // it (the slot then holds undefined), else a new one.
    const std::uint32_t v = name_[in.a];
    if (ssaCtor_ && frame_[0] != name_[0]) {
        // What a construction gives back when the result is no object (counted, in a frame that counts).
        if (def_) {
            loadValue(name_[0], RAX);
            a_.mov(R(0), RAX);
            frame_[0] = name_[0];
        } else {
            ssaSyncEmit({0u});
        }
    }
    loadValue(v, RAX);
    int movedFrom = -1;
    if (mayBeCell(v) && !def_) {  // a deferred frame returns its result without a count
        for (unsigned r = firstLocal(); r < nregs && movedFrom < 0; ++r)
            if (frame_[r] == v) {
                a_.mov(R(r), std::int32_t(kUndefined));
                movedFrom = int(r);
            }
        if (movedFrom < 0)
            retain(RAX);
    }
    if (ssaCtor_ && !def_) {
        // A frame `new` made: a result that is no object gives way to `this` (its count let go, `this` counted).
        Label keep, useThis;
        a_.cmpI8(mem(R13, kFrameConstruct), 0);
        a_.jcc(CE, keep);
        a_.test(RAX, R15);
        a_.jcc(CNE, useThis);
        a_.cmpI8(mem(RAX, kHdrKind), kObjectKind);
        a_.jcc(CE, keep);
        a_.bind(useThis);
        release(RAX);
        a_.mov(RAX, R(0));
        retain(RAX);
        a_.bind(keep);
    }
    std::vector<std::uint64_t> dirty((nregs + 63) / 64, 0);
    ssaPlain_.assign(nregs, 0);
    for (unsigned r = 0; r < nregs; ++r) {
        const std::uint32_t fv = frame_[r];
        const bool undef = fv != ssa::kNone && sval_[fv].isConst && sval_[fv].bits == kUndefined;
        if (!undef)
            dirty[r / 64] |= std::uint64_t(1) << (r % 64);
        if (fv != ssa::kNone && !mayBeCell(fv) && r != in.a)
            ssaPlain_[r] = 1;
    }
    if (movedFrom >= 0)
        ssaPlain_[unsigned(movedFrom)] = 1;  // undefined now
    for (unsigned r = 0; r < nregs; ++r)
        ssaPlain_[r] = ssaPlain_[r] || neverCell_[r];
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    if (std::getenv("RETDBG")) {
        unsigned nd = 0, np = 0, unk = 0;
        for (unsigned r = 1u + code_->nparams; r < nregs; ++r) {
            nd += (dirty[r / 64] >> (r % 64)) & 1;
            np += ssaPlain_[r];
            unk += frame_[r] == ssa::kNone;
        }
        std::fprintf(stderr, "ret @%u nregs %u dirty %u plain %u unknown %u\n", i, nregs, nd, np, unk);
    }
#endif
    ret(i, in, true, &dirty);
    ssaPlain_.clear();
}

/// How element instruction `i` is done in place: 1 on a plain array, 2 on a typed array of `kind`, 3 on `arguments` (a
/// read), 0 not.
int Baseline::ssaElemPlan(std::uint32_t i, bool put, ElemKind* kind)
{
    if (ssaOn_ < 2 || (i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed)) || (!put && ssaPrivateSite(i)))
        return 0;
    const std::uint16_t ep = i < code_->elemProf.size() ? code_->elemProf[i] : 0;
    if (ep == elemprof::kArguments)
        return put ? 0 : 3;  // an `arguments` object only: read in place
    if (ep == elemprof::kNamed)
        return put || !megaTable() ? 0 : 4;  // objects read by a name only: the megamorphic table, in place
    // Nothing noted: tier 1 reads a plain array in place without a note (only its slow path notes), as tier 2 knows.
    if (!(ep & ~(elemprof::kArray | elemprof::kIntArray | elemprof::kNumArray)))
        return 1;
    if (ssaElemMixed(i))
        return 1;  // an array of values in place, the rest by the runtime
    if (typedSiteKind(i, put, kind)) {
        switch (*kind) {
        case ElemKind::Int8: case ElemKind::Uint8: case ElemKind::Int16: case ElemKind::Uint16: case ElemKind::Int32:
        case ElemKind::Uint32: case ElemKind::Float32: case ElemKind::Float64:
            return 2;
        case ElemKind::Uint8Clamped:
            return put ? 0 : 2;
        default:
            return 0;
        }
    }
    return 0;
}

/// Whether the element access at `i` has met arrays of values and other objects (typed arrays, anything): the array is
/// done in place and the rest by the runtime, out of line. Nothing leaves the code for the kind of the object.
bool Baseline::ssaElemMixed(std::uint32_t i) const
{
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    static const bool off = std::getenv("SSA_NOMIXED") != nullptr;
    if (off)
        return false;
#endif
    const std::uint16_t ep = i < code_->elemProf.size() ? code_->elemProf[i] : 0;
    const std::uint8_t plain = elemprof::kArray | elemprof::kIntArray | elemprof::kNumArray;
    // (Not with a typed array of doubles, int32s or bytes: the template reads and writes those in place. pdfjs has two
    // such places and was 1.5% slower with them taken in.)
    return (ep & plain) == elemprof::kArray && (ep & ~plain) != 0 &&
           !(ep & (elemprof::kFloat64 | elemprof::kInt32 | elemprof::kUint8)) &&
           !(code_->code[i].opcode() == Op::GetElem && ssaPrivateSite(i));
}

/// The kinds of plain array (`elemprof`: of values, of int32s, of doubles) the element access at `i` has met; of values
/// when it has noted none.
std::uint8_t Baseline::ssaElemKinds(std::uint32_t i) const
{
    const std::uint16_t ep = i < code_->elemProf.size() ? code_->elemProf[i] : 0;
    const std::uint8_t k = ep & (elemprof::kArray | elemprof::kIntArray | elemprof::kNumArray);
    return k ? k : elemprof::kArray;
}

/// Value `v` in `r` is an object of class `cls` (an array or a typed array), else `bad`.
void Baseline::ssaNeedArray(std::uint32_t v, Reg r, ObjClass cls, Label& bad)
{
    const std::uint8_t fact = cls == ObjClass::Array ? kVArray : kVTyped;
    if (known(v, fact))
        return;
    needObjV(v, r, bad);
    a_.cmpI8(mem(r, kHdrCls), std::uint8_t(cls));
    a_.jcc(CNE, bad);
    ssaKnow(v, std::uint8_t(kVObj | fact));
}

/// `k in a`, made here for an int32 key of an array of values (or of int32s) under its length, at an element that is no
/// hole: true. Anything else leaves, and the next compile calls the runtime (as a loop over an array tests a hole it read,
/// `forEach`: then the test is no call that the values the loop keeps in registers must be saved around).
void Baseline::ssaIn(std::uint32_t i)
{
    const Ins& in = code_->code[i];
    const std::uint32_t vo = name_[in.c], vk = name_[in.b];
    Label& bad = ssaExit(i);
    loadValue(vo, RAX);
    if (!known(vo, kVArray)) {
        needObjV(vo, RAX, bad);
        Label ok;
        a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Array));
        a_.jcc(CE, ok);
        a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::IntArray));
        a_.jcc(CNE, bad);
        a_.bind(ok);
    }
    const Reg x = ssaIndex(vk, bad);
    a_.alu32(7, x, mem(RAX, kArrayLength));
    a_.jcc(CAE, bad);
    a_.mov(RDX, mem(RAX, kArrayElems));
    a_.mov(RAX, ssaIndexed(RDX, x, 8));
    a_.cmpI(RAX, std::int32_t(kHole));
    a_.jcc(CE, bad);
    a_.movImm(RAX, kTrue);
    ssaDef(i, std::uint8_t(kVBool | kVNotCell));
}

/// Value `v` in `r` is a typed array of `kind`, else `bad`.
void Baseline::ssaNeedTyped(std::uint32_t v, Reg r, ElemKind kind, Label& bad)
{
    const bool fact = typedKind_[v] == std::uint8_t(kind);
    if (fact && known(v, kVTyped))
        return;
    needObjV(v, r, bad);
    a_.cmpI8(mem(r, kHdrCls), std::uint8_t(ObjClass::TypedArray));
    a_.jcc(CNE, bad);
    a_.cmpI8(mem(r, kTypedKind), std::uint8_t(kind));
    a_.jcc(CNE, bad);
    ssaKnow(v, fact ? std::uint8_t(kVObj | kVTyped) : kVObj);
}

/// A register whose low half is the index `v`, an int32, else `bad` (`ssaIndexed` is the place of the element then).
Reg Baseline::ssaIndex(std::uint32_t v, Label& bad)
{
    if (Asm::kLowIndex)
        return i32Reg(v, RCX, &bad);
    loadI32(v, RCX, &bad);
    if (sval_[v].rep == kRepTagged)
        a_.mov32(RCX, RCX);
    return RCX;
}

Mem Baseline::ssaIndexed(Reg base, Reg index, std::uint8_t scale) const
{
    Mem m = mem(base, index, scale);
    m.low = Asm::kLowIndex;
    return m;
}

/// The place of element `vi` of `vb`, a typed array of `kind`, which has it, else `bad`. Clobbers rax, rcx, rsi.
/// Whether the plain array element read at `i` has no way to the runtime (`ssaGetElem`): while no exit of it has said
/// otherwise (a miss, a value its representation does not hold).
bool Baseline::ssaElemQuiet(std::uint32_t i) const
{
    return ssaOn_ >= 2 && !ssaElemMixed(i) &&
           !(i < code_->prof.size() && (code_->prof[i] & (opt::kProfFailed | opt::kProfNoSpec | opt::kProfWidened)));
}

/// Whether the result of call `i` (through its template) is taken for an int32 or a number by what it has made: checked
/// right after the call (exit kind 6 goes on after it in the baseline code).
bool Baseline::ssaSpecCall(std::uint32_t i)
{
    if (ssaOn_ < 2 || i >= code_->prof.size() || code_->code[i].opcode() != Op::Call || mathOf_[i] || viewOf_[i] || pushOf_[i] || leafOf_[i] ||
        ssaCharCodeCallee(i) || ssaStrTestCallee(i) || (i < subEqOf_.size() && subEqOf_[i]) ||
        (code_->prof[i] & (opt::kProfFailed | opt::kProfNoSpec)))
        return false;
    const std::uint8_t p = code_->prof[i] & 11;
    return p == 1 || p == 2 || p == 3;
}

/// Whether load `i` (a data property, an upvalue, a box, a value a generator keeps) is taken for a number by what it has made (`CodeBlock::prof`):
/// it reads only (a failed check leaves before it), and has made int32s only, or numbers only.
bool Baseline::ssaSpecLoad(std::uint32_t i)
{
    if (ssaOn_ < 2 || i >= code_->prof.size() || (code_->prof[i] & (opt::kProfFailed | opt::kProfNoSpec)))
        return false;
    const std::uint8_t p = code_->prof[i] & 11;
    if (p != 1 && p != 2 && p != 3)
        return false;
    const Ins& in = code_->code[i];
    switch (in.opcode()) {
    case Op::GetUpval: case Op::GetBox: case Op::GenGet:
        return !sval_[ssa_->defBase[i]].isConst;
    case Op::GetGlobal:
        return !sval_[ssa_->defBase[i]].isConst && ssaGlobalFast(i);
    case Op::GetProp: {
        if (sval_[ssa_->defBase[i]].isConst || !ssaNative(i) || ssaLengthSite(i) || ssaStringProtoIndex(i) >= 0)
            return false;
        const std::vector<ReadEntry> es = ssaReadEntries(i);
        if (es.empty())
            return false;
        for (const ReadEntry& e : es)
            if (e.absent || e.view || e.watched)
                return false;
        return true;
    }
    default:
        return false;
    }
}

Mem Baseline::ssaTypedPlace(std::uint32_t i, std::uint32_t vb, std::uint32_t vi, ElemKind kind, Label& bad)
{
    const std::uint8_t size = kind == ElemKind::Float64 ? 8
                              : kind == ElemKind::Float32 || kind == ElemKind::Int32 || kind == ElemKind::Uint32 ? 4
                              : kind == ElemKind::Int16 || kind == ElemKind::Uint16 ? 2
                                                                                    : 1;
    JSTypedArray* const t = ssaKnownTyped(vb, kind);
    if (t)
        vm_.restOnBytes(t);
    if (t)
        ssaEpochCheck(i);  // a global that stays as it is: where its elements are, and how many, is in the code
    const std::int32_t at = intConst(vi) ? JSValue::raw(sval_[vi].bits).asInt32() : -1;
    if (at >= 0 && at < 4096) {
        if (t) {
            if (std::uint32_t(at) >= t->length)
                a_.jmp(bad);
            a_.movImm(RSI, reinterpret_cast<std::uint64_t>(t->data));
        } else {
            const Reg o = valueReg(vb);
            ssaNeedTyped(vb, o, kind, bad);
            a_.cmpI32(mem(o, kTypedLength), at);
            a_.jcc(CBE, bad);
            a_.mov(RSI, mem(o, kTypedData));
        }
        return mem(RSI, at * size);
    }
    const Reg index = ssaIndex(vi, bad);
    // (`lirGone_`: an access of the same element before this one made the check, `lir::checkElim`.)
    if (t) {
        if (!lirGone_[i]) {
            a_.aluI32(7, index, std::int32_t(t->length));
            a_.jcc(CAE, bad);
        }
        a_.movImm(RSI, reinterpret_cast<std::uint64_t>(t->data));
    } else {
        const Reg o = valueReg(vb);
        ssaNeedTyped(vb, o, kind, bad);
        if (!lirGone_[i]) {
            a_.alu32(7, index, mem(o, kTypedLength));
            a_.jcc(CAE, bad);
        }
        a_.mov(RSI, mem(o, kTypedData));
    }
    return ssaIndexed(RSI, index, size);
}

/// Whether arrays iterate as made (`Symbol.iterator` of `Array.prototype` and `next` of their iterators the language's own).
bool Baseline::ssaArrayIterPristine()
{
    std::uint8_t attrs = 0;
    const JSValue* iter = vm_.protos.array->findOwn(vm_, vm_.atoms.symIterator, &attrs);
    const JSValue* next = vm_.protos.iteratorFamilies[bi::kArrayIterator]->findOwn(vm_, vm_.atoms.next, &attrs);
    return iter && next && *iter == vm_.origArrayValues && *next == vm_.origIteratorNext &&
           !hasReturn(vm_, vm_.protos.iteratorFamilies[bi::kArrayIterator]) &&
           vm_.validityOf(vm_.protos.array)->valid && vm_.validityOf(vm_.protos.iteratorFamilies[bi::kArrayIterator])->valid;
}

/// `iterator`, whose `next` is another register (kept): its state in its place when it is a native iterator with its own `next`
/// that steps in the way `how` (`IterLayout`) or a later one; else to `other`. Clobbers rax, rdx.
void Baseline::ssaTableIter(Reg iterator, Reg next, std::uint8_t how, Label& other)
{
    const IterLayout L = iterLayout();
    a_.test(iterator, R15);
    a_.jcc(CNE, other);
    a_.cmpI8(mem(iterator, kHdrKind), kObjectKind);
    a_.jcc(CNE, other);
    a_.cmpI8(mem(iterator, kHdrCls), std::uint8_t(ObjClass::Iterator));
    a_.jcc(CNE, other);
    a_.aluI(0, iterator, std::int32_t(JSObject::kHeaderBytes));
    a_.cmpI8(mem(iterator, L.how), how);
    a_.jcc(how == L.tableValues ? CNE : CB, other);
    a_.mov32(RAX, mem(iterator, L.family));
    a_.mov(RAX, mem(R12, RAX, 8, kVmNativeNext));
    a_.cmp(RAX, next);
    a_.jcc(CNE, other);
}

/// One step of the Map or Set iterator whose state is in `state`: its entry in rdx. At the end, past a deleted entry or
/// after the table moved its entries: to `cold`, with nothing done. Clobbers rax, rcx, rdi.
void Baseline::ssaTableStep(Reg state, Label& cold)
{
    const IterLayout L = iterLayout();
    const TableLayout T = tableLayout();
    a_.mov(RAX, mem(state, L.table));
    a_.test(RAX, R15);
    a_.jcc(CNE, cold);  // (undefined: it came to its end)
    a_.mov(RDI, mem(state, L.state));
    a_.mov(RDX, mem(RDI, T.entries));
    a_.mov32(RAX, mem(state, L.at));
    // The entry it gave last, while it is where it was (at first, the one before all).
    Label first;
    a_.aluI32(7, RAX, -1);
    a_.jcc(CE, first);
    a_.mov(RCX, RAX);
    a_.shiftI(4, RCX, 5);
    a_.alu(0, RDX, RCX);
    a_.cmp(RDX, mem(RDI, T.entries + 8));
    a_.jcc(CAE, cold);
    a_.mov(RCX, mem(RDX, L.seq));
    a_.cmp(RCX, mem(state, L.last));
    a_.jcc(CNE, cold);
    a_.aluI(0, RDX, 32);
    a_.bind(first);
    a_.cmp(RDX, mem(RDI, T.entries + 8));
    a_.jcc(CAE, cold);
    a_.cmpI8(mem(RDX, T.live), 0);
    a_.jcc(CE, cold);
    a_.aluI32(0, RAX, 1);
    a_.mov32(mem(state, L.at), RAX);
    a_.mov(RCX, mem(RDX, L.seq));
    a_.mov(mem(state, L.last), RCX);
}

/// `JNotPairs`: on when it does not jump, else to `no`.
void Baseline::ssaPairsTest(std::uint32_t i, Label& no)
{
    const Ins& in = code_->code[i];
    loadValue(name_[in.a], RSI);
    loadValue(name_[in.a + 1u], RCX);
    Label iterator, pairs;
    a_.cmp(RCX, R14);
    a_.jcc(CB, iterator);
    needObject(RSI, no);  // (the index in an array or a string, or the walk of a Map)
    a_.cmpI8(mem(RSI, kHdrCls), std::uint8_t(ObjClass::Map));
    a_.jcc(CNE, no);
    a_.aluI32(7, RCX, 0);
    a_.jcc(CL, no);
    a_.jmp(pairs);
    a_.bind(iterator);
    ssaTableIter(RSI, RCX, iterLayout().tablePairs, no);
    a_.bind(pairs);
    // Whether arrays iterate as made is known for one state of the global objects; the runtime looks again in another.
    Label& stale = coldLabels_.emplace_back();
    Label& back = coldLabels_.emplace_back();
    Label& other = coldLabels_.emplace_back();
    a_.mov32(RAX, mem(R12, kVmGlobalEpoch));
    a_.mov32(RDX, mem(R12, kVmArrayIterEpoch));
    a_.cmp(RAX, RDX);
    a_.jcc(CNE, stale);
    a_.bind(back);
    Label on;
    a_.jmp(on);
    a_.bind(other);
    a_.jmp(no);
    a_.bind(on);
    const std::vector<int> keep = ssaLiveRegs();
    ssaStubs_.push_back([this, keep, &stale, &back, &other] {
        a_.bind(stale);
        ssaSaveRegs(keep);
        a_.mov(RDI, R12);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&jitArraysIterate));
        a_.callC(RAX);
        ssaRestoreRegs(keep);
        a_.test32(RAX, RAX);
        a_.jcc(CE, other);
        a_.jmp(back);
    });
}

/// `IterPair`: an entry of a Map or a Set in place, another pair through the helper, out of line.
void Baseline::ssaIterPair(std::uint32_t i)
{
    const Ins& in = code_->code[i];
    const std::uint32_t def = ssa_->defBase[i];
    if (sval_[def].rep != kRepTagged || sval_[def + 1].rep != kRepTagged || sval_[def + 2].rep != kRepTagged) {
        a_.jmp(ssaExit(i));
        return;
    }
    Label& cold = coldLabels_.emplace_back();
    Label& join = coldLabels_.emplace_back();
    const std::vector<std::uint32_t> frameBefore = frame_;
    ssaColdCall(i, &helperThunk<jitIterPair>, curLiveAfter_, cold, join);
    if (ssaFailed_)
        return;
    const std::vector<std::uint32_t> frameAfter = frame_;
    frame_ = frameBefore;
    const IterLayout L = iterLayout();
    const TableLayout T = tableLayout();
    loadValue(name_[in.b], RSI);
    loadValue(name_[in.b + 1u], RCX);
    Label iterator, end, done;
    a_.cmp(RCX, R14);
    a_.jcc(CB, iterator);
    tableWalkStep(end, cold);
    a_.mov(RAX, mem(RDX, T.key));
    a_.mov(RDX, mem(RDX, T.value));
    a_.jmp(done);
    a_.bind(end);
    a_.movImm(RAX, kHole);
    a_.movImm(RDX, kUndefined);
    a_.mov(RCX, RDX);
    a_.jmp(done);
    a_.bind(iterator);
    a_.aluI(0, RSI, std::int32_t(JSObject::kHeaderBytes));
    a_.cmpI8(mem(RSI, L.how), L.tablePairs);
    a_.jcc(CNE, cold);
    ssaTableStep(RSI, cold);
    a_.mov32(RCX, mem(RSI, L.second));
    a_.mov(RAX, mem(RDX, T.key));
    a_.mov(RDX, mem(RDX, RCX, 1));
    loadValue(name_[in.b + 1u], RCX);  // (its `next` stays)
    a_.bind(done);
    for (unsigned k = 0; k < 3; ++k)
        vDef_[def + k] = vKnown_[def + k] = 0;
    name_[in.a] = def;
    storeTagged(def, RAX);
    name_[in.a + 1u] = def + 1;
    storeTagged(def + 1, RDX);
    name_[in.b + 1u] = def + 2;
    storeTagged(def + 2, RCX);
    a_.bind(join);
    frame_ = frameAfter;
}

/// `AsyncRet` right before the `await`: a value that is no object as it is, an object through the helper, out of line.
void Baseline::ssaAsyncRet(std::uint32_t i)
{
    const Ins& in = code_->code[i];
    const std::uint32_t def = ssa_->defBase[i];
    if (sval_[def].rep != kRepTagged) {
        a_.jmp(ssaExit(i));
        return;
    }
    Label& cold = coldLabels_.emplace_back();
    Label& join = coldLabels_.emplace_back();
    Label plain;
    const std::vector<std::uint32_t> frameBefore = frame_;
    ssaColdCall(i, &helperThunk<jitAsyncEnd>, curLiveAfter_, cold, join);
    if (ssaFailed_)
        return;
    const std::vector<std::uint32_t> frameAfter = frame_;
    frame_ = frameBefore;
    loadValue(name_[in.b], RAX);
    needObject(RAX, plain);
    a_.jmp(cold);
    a_.bind(plain);
    vDef_[def] = vKnown_[def] = 0;
    name_[in.a] = def;
    storeTagged(def, RAX);
    a_.bind(join);
    frame_ = frameAfter;
}

/// `IterInit`, `IterNext`, `IterClose` along a plain array (its state an index) in place, as the baseline code does them;
/// another iterator through the helper, out of line (`IterClose` of one leaves).
void Baseline::ssaIter(std::uint32_t i)
{
    const Ins& in = code_->code[i];
    const Op op = in.opcode();
    const std::uint32_t def = ssa_->defBase[i];
    const bool two = op != Op::IterClose;
    if (sval_[def].rep != kRepTagged || (two && sval_[def + 1].rep != kRepTagged)) {
        a_.jmp(ssaExit(i));
        return;
    }
    // An array this block began to walk (`iterFacts_`): the state is the index that many steps make it.
    auto walked = [&](std::uint32_t state, std::uint32_t array) -> const IterFact* {
        for (const IterFact& f : iterFacts_)
            if (f.state == state && (array == ssa::kNone || f.array == array))
                return &f;
        return nullptr;
    };
    const bool strict = ssaOn_ >= 2 && !(i < code_->prof.size() && (code_->prof[i] & opt::kProfFailed));
    if (op == Op::IterClose) {
        // Along an array, or at its end: nothing to close.
        const std::uint32_t vs = name_[in.a + 1u];
        loadValue(vs, RAX);
        if (mayBeCell(vs) && !walked(vs, ssa::kNone)) {
            a_.test(RAX, R15);
            a_.jcc(CE, ssaExit(i));
            // The walk of a Map or a Set: something may have given its iterators a `return`.
            Label& table = coldLabels_.emplace_back();
            Label& back = coldLabels_.emplace_back();
            loadValue(name_[in.a], RSI);
            ifTable(RAX, RSI, table);
            a_.bind(back);
            const std::vector<int> keep = ssaLiveRegs();
            Label& bad = ssaExit(i);
            ssaStubs_.push_back([this, keep, &table, &back, &bad] {
                a_.bind(table);
                ssaSaveRegs(keep);
                a_.mov(RDI, R12);
                a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&jitWalkCloses));
                a_.callC(RAX);
                ssaRestoreRegs(keep);
                a_.test32(RAX, RAX);
                a_.jcc(CNE, bad);
                a_.movImm(RAX, kUndefined);
                a_.jmp(back);
            });
        }
        name_[in.a + 1u] = def;
        vDef_[def] = vKnown_[def] = 0;
        storeTagged(def, RAX);
        return;
    }
    if (op == Op::IterNext && strict) {
        // The next element of an array this block began to walk, with nothing between that could change it: the element
        // at that index. Past its end, or a hole, leaves (this step then goes the general way in the next code).
        const std::uint32_t vb = name_[in.b], vs = name_[in.b + 1u];
        if (const IterFact* f = walked(vs, vb)) {
            const std::uint32_t index = f->index;
            Label& out = ssaExit(i);
            loadValue(vb, RSI);
            a_.cmpI32(mem(RSI, kArrayLength), std::int32_t(index));
            a_.jcc(CBE, out);
            a_.mov(RDX, mem(RSI, kArrayElems));
            a_.mov(RAX, mem(RDX, std::int32_t(8 * index)));
            a_.cmpI(RAX, std::int32_t(kHole));
            a_.jcc(CE, out);
            vDef_[def] = vKnown_[def] = 0;
            vDef_[def + 1] = vKnown_[def + 1] = 0;
            name_[in.a] = def;
            storeTagged(def, RAX);
            a_.movImm(RCX, JSValue::int32(std::int32_t(index + 1)).bits);
            name_[in.b + 1u] = def + 1;
            storeTagged(def + 1, RCX);
            iterFacts_.push_back({def + 1, vb, index + 1});
            return;
        }
    }
    const bool walk = op == Op::IterInit && strict;  // (what is no plain array leaves: the walk is of one for sure)
    Label& cold = walk ? ssaExit(i) : coldLabels_.emplace_back();
    Label& join = coldLabels_.emplace_back();
    const std::vector<std::uint32_t> frameBefore = frame_;
    if (!walk)
        ssaColdCall(i, op == Op::IterInit ? &helperThunk<jitIterInit> : &helperThunk<jitIterNext>, curLiveAfter_, cold, join);
    if (ssaFailed_)
        return;
    const std::vector<std::uint32_t> frameAfter = frame_;
    frame_ = frameBefore;
    const std::uint32_t vb = name_[in.b];
    const unsigned stateReg = op == Op::IterInit ? in.a + 1u : in.b + 1u;
    vDef_[def] = vKnown_[def] = 0;
    vDef_[def + 1] = vKnown_[def + 1] = 0;
    if (op == Op::IterInit && !strict) {
        // A Map or a Set walked in place (the one thing but arrays the site has met).
        loadValue(vb, RSI);
        needObject(RSI, cold);
        tableWalkStart(cold);
        name_[in.a] = def;
        storeTagged(def, RSI);
        name_[stateReg] = def + 1;
        storeTagged(def + 1, RCX);
    } else if (op == Op::IterInit) {
        // A plain array of the shape arrays start with, while arrays iterate as made.
        loadValue(vb, RAX);
        if (!known(vb, kVObj)) {
            a_.test(RAX, R15);
            a_.jcc(CNE, cold);
            a_.cmpI8(mem(RAX, kHdrKind), kObjectKind);
            a_.jcc(CNE, cold);
        }
        needBoxedArray(RAX, cold);
        if (!vm_.arrayRootShape)
            vm_.arrayRootShape = vm_.rootShapeFor(vm_.protos.array, 0)->id;
        a_.cmpI32(mem(RAX, 0), std::int32_t(vm_.arrayRootShape));
        a_.jcc(CNE, cold);
        std::uint8_t attrs = 0;
        const JSValue* iter = vm_.protos.array->findOwn(vm_, vm_.atoms.symIterator, &attrs);
        const JSValue* next = vm_.protos.iteratorFamilies[bi::kArrayIterator]->findOwn(vm_, vm_.atoms.next, &attrs);
        const auto still = [&](ValidityCell* cell, const JSValue* slot, JSValue value) {
            hold(cell);
            a_.movImm(RCX, reinterpret_cast<std::uint64_t>(cell));
            a_.cmpI32(mem(RCX, kValidityValid), 0);
            a_.jcc(CE, cold);
            a_.movImm(RCX, reinterpret_cast<std::uint64_t>(slot));
            a_.movImm(RDX, value.bits);
            a_.cmp(RDX, mem(RCX, 0));
            a_.jcc(CNE, cold);
        };
        still(vm_.validityOf(vm_.protos.array), iter, vm_.origArrayValues);
        still(vm_.validityOf(vm_.protos.iteratorFamilies[bi::kArrayIterator]), next, vm_.origIteratorNext);
        name_[in.a] = def;
        storeTagged(def, RAX);
        a_.mov(RAX, R14);  // the int32 zero
        name_[stateReg] = def + 1;
        storeTagged(def + 1, RAX);
        if (walk)
            iterFacts_.push_back({def + 1, def, 0});
    } else {
        // The state an index: the element at it, and the next index; past the end, the end's mark.
        const std::uint32_t vs = name_[in.b + 1u];
        Label end, done, native, set, ended;
        loadValue(vs, RCX);
        loadValue(vb, RSI);
        a_.cmp(RCX, R14);
        a_.jcc(CB, strict ? cold : native);
        if (!known(vb, kVObj)) {
            a_.test(RSI, R15);
            a_.jcc(CNE, cold);
            a_.cmpI8(mem(RSI, kHdrKind), kObjectKind);
            a_.jcc(CNE, cold);
        }
        needBoxedArray(RSI, strict ? cold : set);
        a_.mov32(RCX, RCX);
        a_.alu32(7, RCX, mem(RSI, kArrayLength));
        a_.jcc(CAE, end);
        a_.mov(RDX, mem(RSI, kArrayElems));
        a_.mov(RAX, ssaIndexed(RDX, RCX, 8));
        a_.cmpI(RAX, std::int32_t(kHole));
        a_.jcc(CE, cold);  // a hole is read through the prototypes (`jitIterNext`)
        a_.aluI32(0, RCX, 1);
        a_.or_(RCX, R14);
        a_.jmp(done);
        a_.bind(end);
        if (in.c)
            a_.movImm(RCX, JSValue::int32(kIterEnded).bits);
        else
            a_.or_(RCX, R14);  // as it was
        a_.movImm(RAX, in.c ? kUndefined : kHole);
        if (!strict) {
            a_.jmp(done);
            // The walk of a Set.
            a_.bind(set);
            a_.cmpI8(mem(RSI, kHdrCls), std::uint8_t(ObjClass::Set));
            a_.jcc(CNE, cold);
            tableWalkStep(ended, cold);
            a_.mov(RAX, mem(RDX, tableLayout().key));
            a_.jmp(done);
            a_.bind(ended);
            a_.movImm(RCX, kUndefined);
            a_.movImm(RAX, in.c ? kUndefined : kHole);
            a_.jmp(done);
            // The values or the keys of a Map or a Set, whose `next` stays the state.
            a_.bind(native);
            ssaTableIter(RSI, RCX, iterLayout().tableValues, cold);
            ssaTableStep(RSI, cold);
            a_.mov32(RCX, mem(RSI, iterLayout().first));
            a_.mov(RAX, mem(RDX, RCX, 1));
            loadValue(vs, RCX);
        }
        a_.bind(done);
        name_[in.a] = def;
        storeTagged(def, RAX);
        name_[stateReg] = def + 1;
        storeTagged(def + 1, RCX);
    }
    a_.bind(join);
    if (!walk)
        frame_ = frameAfter;
}

/// The element `index` of `o`, an object, read as the result of `i` when `o` is an array of doubles or of int32s (those
/// of the two that `kinds` has), and on to `done`; else what follows. A hole or past the end goes to `missing`, an
/// element the result's representation does not hold to `other`. Clobbers rax, rdx, xmm0, xmm1.
void Baseline::ssaKindReads(std::uint32_t i, std::uint32_t vb, Reg o, Reg index, std::uint8_t kinds, Label& bad,
                            Label& missing, Label& other, Label& done)
{
    const std::uint8_t rep = sval_[ssa_->defBase[i]].rep;
    // The array's kind: known already, or looked at. The only kind the place has met is known after it (`bad` else).
    auto kindIs = [&](std::uint8_t kind, std::uint8_t fact, ObjClass cls, Label& next) {
        if (known(vb, fact))
            return;
        a_.cmpI8(mem(o, kHdrCls), std::uint8_t(cls));
        a_.jcc(CNE, kinds == kind ? bad : next);
        if (kinds == kind)
            ssaKnow(vb, std::uint8_t(kVObj | fact));
    };
    if (kinds & elemprof::kNumArray) {
        Label next;
        kindIs(elemprof::kNumArray, kVNumArr, ObjClass::NumArray, next);
        if (!noBound_[i]) {  // (`noBound_`: the loop's test has made it)
            a_.alu32(7, index, mem(o, kArrayLength));  // unsigned: below zero is past the end
            a_.jcc(CAE, missing);
        }
        a_.mov(RDX, mem(o, kArrayElems));
        const int x = rep == kRepF64 ? defF64Reg(i) : 0;
        a_.movsdLoad(x, ssaIndexed(RDX, index, 8));
        if (rep == kRepF64) {
            // A NaN is a hole or a number: told apart out of line.
            Label& nan = coldLabels_.emplace_back();
            Label& back = coldLabels_.emplace_back();
            a_.ucomisd(x, x);
            a_.jcc(CP, nan);
            a_.bind(back);
            ssaStubs_.push_back([this, x, &nan, &back, &missing] {
                a_.bind(nan);
                a_.movqFromX(RDX, x);
                a_.movImm(RAX, JSArray::kNumHole);
                a_.cmp(RDX, RAX);
                a_.jcc(CE, missing);
                a_.jmp(back);
            });
            ssaDefF64(i, x);
        } else {
            // A whole number that is an int32 (and no negative zero) is one; the rest is a double, a NaN, or a hole.
            Label real;
            exactInt32(RAX, 0, real);
            if (rep == kRepI32) {
                ssaDefI32(i);
            } else {
                a_.or_(RAX, R14);
                ssaDef(i, 0);
            }
            a_.jmp(done);
            a_.bind(real);
            a_.movqFromX(RDX, 0);
            a_.movImm(RAX, JSArray::kNumHole);
            a_.cmp(RDX, RAX);
            a_.jcc(CE, missing);
            if (rep == kRepI32) {
                a_.jmp(other);
            } else {
                boxDoubleTo(RAX, 0);
                ssaDef(i, 0);
            }
        }
        if (kinds != elemprof::kNumArray || rep == kRepTagged)
            a_.jmp(done);  // (else `done` is what follows)
        a_.bind(next);
    }
    if (kinds & elemprof::kIntArray) {
        Label next;
        kindIs(elemprof::kIntArray, kVIntArr, ObjClass::IntArray, next);
        if (!noBound_[i]) {
            a_.alu32(7, index, mem(o, kArrayLength));
            a_.jcc(CAE, missing);
        }
        a_.mov(RDX, mem(o, kArrayElems));
        a_.mov(RAX, ssaIndexed(RDX, index, 8));
        a_.cmpI(RAX, std::int32_t(kHole));
        a_.jcc(CE, missing);
        if (rep == kRepF64) {
            const int x = defF64Reg(i);
            a_.cvtsi2sd32(x, RAX);
            ssaDefF64(i, x, true);
        } else if (rep == kRepI32) {
            ssaDefI32(i);
        } else {
            ssaDef(i, 0);
        }
        if (kinds != elemprof::kIntArray || rep == kRepTagged)
            a_.jmp(done);
        a_.bind(next);
    }
}

bool Baseline::ssaGetElem(std::uint32_t i)
{
    const Ins& in = code_->code[i];
    ElemKind kind = ElemKind::Int8;
    const int plan = ssaElemPlan(i, false, &kind);
    if (!plan)
        return false;
    const std::uint32_t vb = name_[in.b], vi = name_[in.c];
    if (plan == 4) {
        // An object read by a name: where the megamorphic table says objects of its shape find it (its keys are atoms,
        // compared by address: a number or a string not interned misses); anything else is the runtime's, out of line.
        const std::uint32_t def = ssa_->defBase[i];
        Label& cold = coldLabels_.emplace_back();
        Label& join = coldLabels_.emplace_back();
        const std::vector<std::uint32_t> frameBefore = frame_;
        ssaColdCall(i, &helperThunk<jitGetElem>, curLiveAfter_, cold, join);
        if (ssaFailed_)
            return true;
        const std::vector<std::uint32_t> frameAfter = frame_;
        frame_ = frameBefore;
        loadValue(vi, RCX);
        loadValue(vb, RAX);
        if (!known(vb, kVObj)) {
            a_.test(RAX, R15);
            a_.jcc(CNE, cold);
            a_.cmpI8(mem(RAX, kHdrKind), kObjectKind);
            a_.jcc(CNE, cold);
        }
        wordName();
        megaFind(cold);
        megaLoad(a_);
        if (sval_[def].rep == kRepI32) {
            needInt(RAX, ssaExit(i));
            ssaDefI32(i);
        } else if (sval_[def].rep == kRepF64) {
            const int x = sval_[def].reg >= 0 ? sval_[def].reg : 0;
            unboxDouble(x, RAX, RDX, &ssaExit(i));
            ssaDefF64(i, x, true);
        } else {
            ssaDef(i, 0);
        }
        a_.bind(join);
        frame_ = frameAfter;
        ssaForgetShapes();
        return true;
    }
    if (plan == 3) {
        // `arguments`: its elements are values; a hole or past the end leaves (its prototype is not an array's).
        Label& bad = ssaExit(i);
        const Reg index = ssaIndex(vi, bad);
        const Reg o = valueReg(vb);
        needObjV(vb, o, bad);
        a_.cmpI8(mem(o, kHdrCls), std::uint8_t(ObjClass::Arguments));
        a_.jcc(CNE, bad);
        a_.alu32(7, index, mem(o, kArrayLength));  // unsigned: below zero is past the end
        a_.jcc(CAE, bad);
        a_.mov(RDX, mem(o, kArrayElems));
        a_.mov(RAX, ssaIndexed(RDX, index, 8));
        a_.cmpI(RAX, std::int32_t(kHole));
        a_.jcc(CE, bad);
        const std::uint32_t def = ssa_->defBase[i];
        if (sval_[def].rep == kRepI32) {
            needInt(RAX, bad);
            ssaDefI32(i);
        } else if (sval_[def].rep == kRepF64) {
            const int x = sval_[def].reg >= 0 ? sval_[def].reg : 0;
            unboxDouble(x, RAX, RDX, &bad);
            ssaDefF64(i, x, true);
        } else {
            ssaDef(i, 0);
        }
        return true;
    }
    if (plan == 1 && ssaElemQuiet(i)) {
        // No way to the runtime, so nothing here can run other code: a hole or past the end is undefined where holes are
        // (`plainHoleGuard`); anything else leaves (exit kind 4: the next compile calls the runtime there).
        Label& bad = ssaExit(i);
        ssaExits_.push_back(SsaExit{i, name_, frame_, liveBefore_, Label{}});
        ssaExits_.back().kind = 4;
        Label& miss = ssaExits_.back().label;
        const Reg index = ssaIndex(vi, bad);
        const Reg o = valueReg(vb);
        const std::uint32_t def = ssa_->defBase[i];
        const bool tagged = sval_[def].rep == kRepTagged;
        // (A later access that relies on this one's checks, `lirChecked_`: no element leaves the code.)
        const bool soft = tagged && !lirChecked_[i];
        Label& hole = coldLabels_.emplace_back();
        Label& done = coldLabels_.emplace_back();
        ssaConstKind(i, vb);
        const std::uint8_t kinds = ssaKindsOf(i, vb);
        if (kinds == elemprof::kArray) {
            ssaNeedArray(vb, o, ObjClass::Array, bad);
        } else {
            // An array of doubles or of int32s first; one of values, if the site has met one, is what is left.
            needObjV(vb, o, bad);
            ssaKindReads(i, vb, o, index, kinds, bad, soft ? hole : miss, miss, done);
            if (kinds & elemprof::kArray) {
                a_.cmpI8(mem(o, kHdrCls), std::uint8_t(ObjClass::Array));
                a_.jcc(CNE, bad);
            } else if (tagged || kinds == (elemprof::kIntArray | elemprof::kNumArray)) {
                a_.jmp(bad);
            }
        }
        if (kinds & elemprof::kArray) {
            if (!noBound_[i]) {
                a_.alu32(7, index, mem(o, kArrayLength));  // unsigned: below zero is past the end
                a_.jcc(CAE, soft ? hole : miss);
            }
            a_.mov(RDX, mem(o, kArrayElems));
            a_.mov(RAX, ssaIndexed(RDX, index, 8));
            a_.cmpI(RAX, std::int32_t(kHole));
            a_.jcc(CE, soft ? hole : miss);
            if (tagged) {
                ssaDef(i, 0);
                a_.jmp(done);
            } else if (sval_[def].rep == kRepI32) {
                needInt(RAX, miss);
                ssaDefI32(i);
            } else {
                const int x = sval_[def].reg >= 0 ? sval_[def].reg : 0;
                unboxDouble(x, RAX, RDX, &miss);
                ssaDefF64(i, x, true);
            }
        }
        if (soft) {
            a_.bind(hole);
            loadValue(vb, RAX);
            if (plainHoleGuard(RDX, miss, i)) {
                a_.movImm(RAX, kUndefined);
                ssaDef(i, 0);
            } else {
                a_.jmp(miss);
            }
        }
        a_.bind(done);
        return true;
    }
    if (plan == 1) {
        // Anything but an element the array has: the runtime's, out of line.
        Label& cold = coldLabels_.emplace_back();
        Label& join = coldLabels_.emplace_back();
        const std::vector<std::uint32_t> frameBefore = frame_;
        ssaColdCall(i, &helperThunk<jitGetElem>, curLiveAfter_, cold, join);
        if (ssaFailed_)
            return true;
        const std::vector<std::uint32_t> frameAfter = frame_;
        frame_ = frameBefore;
        // Not an int32 index or not an array: leave (what is known after holds on both ways back to `join`).
        Label& bad = ssaExit(i);
        const Reg index = ssaIndex(vi, bad);
        const Reg o = valueReg(vb);
        // A boxed result: a hole, or past the end, of an array whose prototypes have no elements is undefined, here.
        const std::uint32_t def = ssa_->defBase[i];
        const bool tagged = sval_[def].rep == kRepTagged;
        Label& hole = coldLabels_.emplace_back();
        Label& missing = tagged ? hole : cold;
        ssaConstKind(i, vb);
        const std::uint8_t kinds = ssaKindsOf(i, vb);
        if (ssaElemMixed(i) && !known(vb, kVArray)) {
            needObjV(vb, o, bad);
            a_.cmpI8(mem(o, kHdrCls), std::uint8_t(ObjClass::Array));
            a_.jcc(CNE, cold);
        } else if (kinds == elemprof::kArray) {
            ssaNeedArray(vb, o, ObjClass::Array, bad);
        } else {
            needObjV(vb, o, bad);
            ssaKindReads(i, vb, o, index, kinds, bad, missing, bad, join);
            if (kinds & elemprof::kArray) {
                a_.cmpI8(mem(o, kHdrCls), std::uint8_t(ObjClass::Array));
                a_.jcc(CNE, bad);
            } else if (tagged || kinds == (elemprof::kIntArray | elemprof::kNumArray)) {
                a_.jmp(bad);
            }
        }
        if (kinds & elemprof::kArray) {
            if (!noBound_[i]) {
                a_.alu32(7, index, mem(o, kArrayLength));  // unsigned: below zero is past the end
                a_.jcc(CAE, missing);
            }
            a_.mov(RDX, mem(o, kArrayElems));
            a_.mov(RAX, ssaIndexed(RDX, index, 8));
            a_.cmpI(RAX, std::int32_t(kHole));
            a_.jcc(CE, missing);
            if (tagged) {
                ssaDef(i, 0);
                a_.jmp(join);
            } else if (sval_[def].rep == kRepI32) {
                needInt(RAX, bad);
                ssaDefI32(i);
                a_.jmp(join);
            } else if (sval_[def].rep == kRepF64) {
                const int x = sval_[def].reg >= 0 ? sval_[def].reg : 0;
                unboxDouble(x, RAX, RDX, &bad);
                ssaDefF64(i, x, true);
                a_.jmp(join);
            } else {
                ssaDef(i, 0);
                a_.jmp(join);
            }
        }
        if (tagged) {
            a_.bind(hole);
            loadValue(vb, RAX);
            if (plainHoleGuard(RDX, cold, i)) {
                a_.movImm(RAX, kUndefined);
                ssaDef(i, 0);
            } else {
                a_.jmp(cold);
            }
        }
        a_.bind(join);
        frame_ = frameAfter;
        ssaForgetShapes();
        return true;
    }
    const Mem place = ssaTypedPlace(i, vb, vi, kind, ssaExit(i));
    const int x = defF64Reg(i);
    const Reg d = defI32Reg(i);
    switch (kind) {
    case ElemKind::Float64:
        a_.movsdLoad(x, place);
        ssaDefF64(i, x);
        return true;
    case ElemKind::Float32:
        a_.movssLoad(x, place);
        a_.cvtss2sd(x, x);
        ssaDefF64(i, x);
        return true;
    case ElemKind::Uint32:  // past int32 it is a double, so always a double, or what ToInt32 makes of it
        if (sval_[ssa_->defBase[i]].rep == kRepI32) {
            a_.mov32(d, place);
            break;
        }
        a_.mov32(RAX, place);
        a_.cvtsi2sd64(x, RAX);
        ssaDefF64(i, x);
        return true;
    case ElemKind::Int32: a_.mov32(d, place); break;
    case ElemKind::Int16: a_.movsx16(d, place); break;
    case ElemKind::Uint16: a_.movzx16(d, place); break;
    case ElemKind::Int8: a_.movsx8(d, place); break;
    default: a_.movzx8(d, place); break;  // Uint8, Uint8Clamped
    }
    if (sval_[ssa_->defBase[i]].rep == kRepF64) {
        // (The plan made the value a double, as for a phi of doubles: the int32 read, converted.)
        a_.cvtsi2sd32(x, d);
        ssaDefF64(i, x);
        return true;
    }
    ssaDefI32(i, d);
    return true;
}

bool Baseline::ssaPutElem(std::uint32_t i, const ssa::Bits& liveAfter)
{
    const Ins& in = code_->code[i];
    ElemKind kind = ElemKind::Int8;
    const int plan = ssaElemPlan(i, true, &kind);
    if (!plan)
        return false;
    const std::uint32_t vb = name_[in.a], vi = name_[in.b], vx = name_[in.c];
    if (plan == 2) {
        Label& bad = ssaExit(i);
        const bool flt = kind == ElemKind::Float64 || kind == ElemKind::Float32;
        int x = 0;
        Reg r = RDI;
        if (!flt)
            r = i32Reg(vx, RDI, &bad);
        else if (!sval_[vx].isConst && sval_[vx].rep == kRepF64 && sval_[vx].reg >= 0)
            x = sval_[vx].reg;
        else
            loadF64(vx, 0, &bad);
        const Mem place = ssaTypedPlace(i, vb, vi, kind, bad);
        switch (kind) {
        case ElemKind::Float64: a_.movsdStore(place, x); break;
        case ElemKind::Float32: a_.cvtsd2ss(0, x); a_.movssStore(place, 0); break;
        case ElemKind::Int32: case ElemKind::Uint32: a_.mov32(place, r); break;
        case ElemKind::Int16: case ElemKind::Uint16: a_.mov16(place, r); break;
        default: a_.mov8(place, r); break;
        }
        return true;
    }
    if (lirGone_[i]) {
        // The element is there: a read of it before this store left the code otherwise, and nothing between them takes
        // elements away (`lir::checkElim`). An int32 into an array of int32s, or a number into an array of doubles, is
        // stored with no check and no way to the runtime. Another kind of array leaves; a NaN leaves, and the next
        // compile calls the runtime here (exit kind 4).
        Label& bad = ssaExit(i);
        if (!ssaQuietStore(i, vx)) {
            a_.jmp(bad);
            return true;
        }
        ssaExits_.push_back(SsaExit{i, name_, frame_, liveBefore_, Label{}});
        ssaExits_.back().kind = 4;
        Label& miss = ssaExits_.back().label;
        const bool dbl = ssaElemKinds(i) == elemprof::kNumArray;
        const std::uint8_t fact = dbl ? kVNumArr : kVIntArr;
        const Reg index = ssaIndex(vi, bad);
        const Reg o = valueReg(vb);
        if (!known(vb, fact)) {
            needObjV(vb, o, bad);
            a_.cmpI8(mem(o, kHdrCls), std::uint8_t(dbl ? ObjClass::NumArray : ObjClass::IntArray));
            a_.jcc(CNE, bad);
            ssaKnow(vb, std::uint8_t(kVObj | fact));
        }
        if (dbl) {
            int x = 0;
            if (!sval_[vx].isConst && sval_[vx].rep == kRepF64 && sval_[vx].reg >= 0)
                x = sval_[vx].reg;
            else
                loadF64(vx, 0, &bad);
            a_.ucomisd(x, x);
            a_.jcc(CP, miss);
            a_.mov(RDX, mem(o, kArrayElems));
            a_.movsdStore(ssaIndexed(RDX, index, 8), x);
        } else {
            loadValue(vx, RSI);
            a_.mov(RDX, mem(o, kArrayElems));
            a_.mov(ssaIndexed(RDX, index, 8), RSI);
        }
        return true;
    }
    // A plain array, an element it has (no append, no hole). A number over a number (the array holds numbers only) lets
    // nothing go; anything else may, so every live value gets an owner first.
    const bool number = known(vx, kVInt) || sval_[vx].rep == kRepF64 ||
                        (sval_[vx].isConst && JSValue::raw(sval_[vx].bits).isNumber());
    if (!number) {
        ssaSync({}, liveAfter, std::vector<std::uint8_t>(code_->nregs, 0));
        if (ssaFailed_)
            return true;
    }
    // Anything but a store over an element the array has (an append, a hole, another object): the runtime's, out of line.
    Label& bad = coldLabels_.emplace_back();
    Label& join = coldLabels_.emplace_back();
    const std::vector<std::uint32_t> frameBefore = frame_;
    ssaColdCall(i, &helperThunk<jitPutElem>, liveAfter, bad, join);
    if (ssaFailed_)
        return true;
    const std::vector<std::uint32_t> frameAfter = frame_;
    frame_ = frameBefore;
    struct Done
    {
        Baseline* self;
        Label* join;
        std::vector<std::uint32_t> after;
        ~Done()
        {
            self->a_.bind(*join);
            self->frame_ = after;
            self->ssaForgetShapes();
        }
    } done{this, &join, frameAfter};
    {
        Label& out = ssaExit(i);
        loadI32(vi, RCX, &out);
        a_.mov32(RCX, RCX);
        loadValue(vb, RAX);
        ssaConstKind(i, vb);
        const std::uint8_t kinds = ssaKindsOf(i, vb);
        if (ssaElemMixed(i) && !known(vb, kVArray)) {
            needObjV(vb, RAX, out);
            a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Array));
            a_.jcc(CNE, bad);
        } else if (kinds == elemprof::kArray) {
            ssaNeedArray(vb, RAX, ObjClass::Array, out);
        } else {
            // An array of doubles or of int32s (never frozen, always extensible) takes what it holds, over an element or
            // right behind the last, with nothing to count or let go of. Anything else is the runtime's, which changes
            // the array's kind: a hole, no room, a value of another kind.
            needObjV(vb, RAX, out);
            for (const bool dbl : {true, false}) {
                if (!(kinds & (dbl ? elemprof::kNumArray : elemprof::kIntArray)))
                    continue;
                Label next, append;
                const std::uint8_t fact = dbl ? kVNumArr : kVIntArr;
                const bool only = kinds == (dbl ? elemprof::kNumArray : elemprof::kIntArray);
                if (!known(vb, fact)) {
                    a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(dbl ? ObjClass::NumArray : ObjClass::IntArray));
                    a_.jcc(CNE, only ? out : next);
                    if (only)
                        ssaKnow(vb, std::uint8_t(kVObj | fact));
                }
                const bool f64 = !sval_[vx].isConst && sval_[vx].rep == kRepF64;
                int x = 0;
                if (dbl || f64) {
                    if (f64 && sval_[vx].reg >= 0)
                        x = sval_[vx].reg;
                    else
                        loadF64(vx, 0, &bad);
                }
                if (dbl) {
                    a_.ucomisd(x, x);
                    a_.jcc(CP, bad);  // a NaN: the runtime stores the one that is no hole
                } else if (f64) {
                    // A whole double is stored as the int32 it is (zero: only the one that is not negative).
                    if (Asm::hasToInt32()) {
                        a_.toInt32Exact(RSI, x);
                        a_.jcc(CNE, bad);
                    } else {
                        Label nonZero;
                        a_.cvttsd2si32(RSI, x);
                        a_.cvtsi2sd32(1, RSI);
                        a_.ucomisd(x, 1);
                        a_.jcc(CNE, bad);
                        a_.jcc(CP, bad);
                        a_.test32(RSI, RSI);
                        a_.jcc(CNE, nonZero);
                        a_.movqFromX(RDX, x);
                        a_.test(RDX, RDX);
                        a_.jcc(CNE, bad);
                        a_.bind(nonZero);
                    }
                    a_.or_(RSI, R14);
                } else {
                    loadValue(vx, RSI);
                    if (!known(vx, kVInt) && !(sval_[vx].rep == kRepI32 && !sval_[vx].isConst))
                        needInt(RSI, bad);
                }
                a_.alu32(7, RCX, mem(RAX, kArrayLength));
                a_.jcc(CAE, append);
                a_.mov(RDX, mem(RAX, kArrayElems));
                a_.lea(RDX, mem(RDX, RCX, 8));
                // A hole of a plain array whose prototypes nothing can intercept a store with (`plainHoleGuard`): filled.
                Label& hole = coldLabels_.emplace_back();
                Label& store = coldLabels_.emplace_back();
                if (dbl) {
                    a_.movImm(RDI, JSArray::kNumHole);
                    a_.cmp(RDI, mem(RDX, 0));
                    a_.jcc(CE, hole);
                    a_.bind(store);
                    a_.movsdStore(mem(RDX, 0), x);
                } else {
                    a_.cmpI(mem(RDX, 0), std::int32_t(kHole));
                    a_.jcc(CE, hole);
                    a_.bind(store);
                    a_.mov(mem(RDX, 0), RSI);
                }
                a_.jmp(join);
                ssaStubs_.push_back([this, i, &hole, &store, &bad] {
                    a_.bind(hole);
                    if (plainHoleGuard(RDI, bad, i))
                        a_.jmp(store);
                    else
                        a_.jmp(bad);
                });
                a_.bind(append);
                a_.alu32(7, RCX, mem(RAX, kArrayLength));
                a_.jcc(CNE, bad);
                a_.alu32(7, RCX, mem(RAX, kArrayCapacity));
                a_.jcc(CAE, bad);
                if (!plainHoleGuard(RDX, bad, i)) {
                    a_.jmp(bad);
                    a_.bind(next);
                    continue;
                }
                a_.mov(RDX, mem(RAX, kArrayElems));
                if (dbl)
                    a_.movsdStore(mem(RDX, RCX, 8), x);
                else
                    a_.mov(mem(RDX, RCX, 8), RSI);
                a_.inc32(mem(RAX, kArrayLength));
                a_.jmp(join);
                a_.bind(next);
            }
            if (!(kinds & elemprof::kArray)) {
                a_.jmp(out);
                return true;
            }
            a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Array));
            a_.jcc(CNE, out);
        }
    }
    a_.testI8(mem(RAX, kHdrFlags), std::uint8_t(cellflags::kFrozen | cellflags::kNotExtensible));
    a_.jcc(CNE, bad);
    Label append;
    a_.alu32(7, RCX, mem(RAX, kArrayLength));
    a_.jcc(CAE, append);
    a_.mov(RDX, mem(RAX, kArrayElems));
    a_.lea(RDX, mem(RDX, RCX, 8));
    // A hole of a plain array whose prototypes nothing can intercept a store with (`plainHoleGuard`): filled here.
    Label hole;
    Label overNumber;
    if (number) {
        // Below `packed` every element is a number: stored without a look at the old one (no load to wait for).
        a_.alu32(7, RCX, mem(RAX, kArrayPacked));
        a_.jcc(CB, overNumber);
        // A number over a number: nothing to count or let go of.
        a_.mov(RDI, mem(RDX, 0));
        a_.cmpI(RDI, std::int32_t(kHole));
        a_.jcc(CE, hole);
        a_.test(RDI, R14);
        a_.jcc(CE, bad);
    } else {
        a_.cmpI(mem(RDX, 0), std::int32_t(kHole));
        a_.jcc(CE, hole);
    }
    loadValue(vx, RSI);
    auto fillHole = [&]() {
        // Below `packed` there is no hole: the index is at or above it.
        a_.bind(hole);
        if (!plainHoleGuard(RDI, bad, i)) {
            a_.jmp(bad);
            return;
        }
        loadValue(vx, RSI);
        if (number) {
            packAt(RAX, RCX);
        } else {
            retain(RSI);
            Label stored;
            a_.test(RSI, R14);
            a_.jcc(CE, stored);
            packAt(RAX, RCX);
            a_.bind(stored);
        }
        a_.mov(mem(RDX, 0), RSI);
    };
    auto appendHere = [&]() {
        a_.jmp(join);
        a_.bind(append);
        loadValue(vx, RSI);
        appendAt(number, bad, i);
    };
    if (number) {
        // A number over a number: `packed` (a lower bound) stays right as it is.
        a_.bind(overNumber);
        loadValue(vx, RSI);
        a_.mov(mem(RDX, 0), RSI);
        a_.jmp(join);
        fillHole();
        appendHere();
        return true;
    }
    retain(RSI);
    Label isNumber, stored;
    a_.test(RSI, R14);
    a_.jcc(CNE, isNumber);
    unpackAt(RAX, RCX);
    a_.jmp(stored);
    a_.bind(isNumber);
    packAt(RAX, RCX);
    a_.bind(stored);
    a_.mov(RDI, mem(RDX, 0));
    a_.mov(mem(RDX, 0), RSI);
    release(RDI);
    a_.jmp(join);
    fillHole();
    appendHere();
    return true;
}

/// Value `v` converted by ToInt32 into the low half of `dst` (a double truncates), else `bad`. Clobbers rdx, xmm0.
void Baseline::loadToInt32(std::uint32_t v, Reg dst, Label& bad)
{
    const SVal& s = sval_[v];
    if (s.isConst) {
        const JSValue k = JSValue::raw(s.bits);
        if (k.isInt32()) {
            a_.movImm(dst, std::uint32_t(k.asInt32()));
        } else if (k.isDouble()) {
            const double d = k.asDouble();
            std::int32_t r = 0;
            if (d == d && d > -9.2e18 && d < 9.2e18)
                r = std::int32_t(std::uint32_t(std::uint64_t(std::int64_t(d))));
            else
                a_.jmp(bad);
            a_.movImm(dst, std::uint32_t(r));
        } else {
            a_.jmp(bad);
        }
        return;
    }
    if (s.rep == kRepF64 || (s.rep == kRepTagged && !known(v, kVInt))) {
        Label done;
        int x = 0;
        if (s.rep == kRepF64) {
            if (s.reg >= 0)
                x = s.reg;
            else
                loadF64(v, 0, nullptr);
        } else {
            Label dbl;
            loadValue(v, dst);
            a_.cmp(dst, R14);
            a_.jcc(CB, dbl);
            a_.jmp(done);
            Label number;
            a_.bind(dbl);
            a_.test(dst, R14);
            a_.jcc(CNE, number);
            primToInt32(dst, dst, bad);
            a_.jmp(done);
            a_.bind(number);
            a_.mov(RDX, dst);
            a_.sub(RDX, RBP);
            a_.movqToX(0, RDX);
        }
        if (Asm::hasToInt32()) {
            a_.toInt32(dst, x);
            if (s.rep != kRepF64) {
                a_.bind(done);
                a_.mov32(dst, dst);
            }
            return;
        }
        // The low half of the truncation, for a double that fits 64 bits; else the interpreter's.
        a_.cvttsd2si64(dst, x);
        a_.movImm(RDX, std::uint64_t(1) << 63);
        a_.cmp(dst, RDX);
        a_.jcc(CE, bad);
        a_.bind(done);
        a_.mov32(dst, dst);
        return;
    }
    loadI32(v, dst, nullptr);
}

/// A relation of `va` and `vb` (or the int32 `imm`): `then(c)` is called with the flags set and `c` the condition that is
/// true when it holds; for int32s, for doubles, or (values whose kind is not known) both, at run time. Not numbers: `bad`.
template <typename Then>
void Baseline::ssaRelation(std::uint32_t i, std::uint32_t va, std::uint32_t vb, std::int32_t imm, bool isImm,
                           Label& bad, Then then)
{
    const Relation rel = relationOf(code_->code[i].opcode());
    auto isDouble = [&](std::uint32_t v) {
        return sval_[v].isConst ? JSValue::raw(sval_[v].bits).isDouble() : sval_[v].rep == kRepF64;
    };
    const bool aI = known(va, kVInt), bI = isImm || known(vb, kVInt);
    auto doubles = [&]() {
        loadF64(va, 0, &bad);
        if (isImm) {
            a_.movImm(RDX, std::uint32_t(imm));
            a_.cvtsi2sd32(1, RDX);
        } else {
            loadF64(vb, 1, &bad);
        }
        if (rel.swap)
            a_.ucomisd(1, 0);
        else
            a_.ucomisd(0, 1);
        then(rel.dc, true);
    };
    if (aI && bI) {
        const Reg ra = i32Reg(va, RAX);
        if (isImm)
            a_.aluI32(7, ra, imm);
        else if (sval_[vb].isConst)
            a_.aluI32(7, ra, JSValue::raw(sval_[vb].bits).asInt32());
        else
            a_.alu32(7, ra, i32Reg(vb, RCX));
        then(rel.ic, true);
        return;
    }
    if (isDouble(va) || (!isImm && isDouble(vb))) {
        doubles();
        return;
    }
    // Not known: two int32s compare as such, anything else as doubles.
    const std::vector<std::uint32_t> st = frame_;
    Label dbl;
    if (!isImm && (aI || bI)) {
        // One is an int32 already: only the other is looked at.
        const std::uint32_t other = aI ? vb : va;
        const Reg o = valueReg(other);
        a_.cmp(o, R14);
        a_.jcc(CB, dbl);
        const std::uint32_t known = aI ? va : vb;
        if (bI && sval_[vb].isConst) {
            a_.aluI32(7, o, JSValue::raw(sval_[vb].bits).asInt32());
        } else {
            const Reg k = i32Reg(known, RCX);
            a_.alu32(7, aI ? k : o, aI ? o : k);
        }
        then(rel.ic, false);
        a_.bind(dbl);
        frame_ = st;
        doubles();
        return;
    }
    const Reg ra = valueReg(va);
    if (isImm) {
        a_.cmp(ra, R14);
        a_.jcc(CB, dbl);
        a_.aluI32(7, ra, imm);
    } else {
        loadValue(vb, RCX);
        a_.mov(RDX, ra);
        a_.and_(RDX, RCX);
        a_.cmp(RDX, R14);
        a_.jcc(CB, dbl);
        a_.alu32(7, ra, RCX);
    }
    then(rel.ic, false);
    a_.bind(dbl);
    frame_ = st;
    doubles();
}

/// `GenAt` to `GenFn`: loads and stores of a generator's state, in its cell.
void Baseline::ssaGenOp(std::uint32_t i)
{
    const Ins& in = code_->code[i];
    const Op op = in.opcode();
    const GenLayout& L = genLayout();
    const bool reads = op == Op::GenAt || op == Op::GenGet || op == Op::GenFn;
    const std::uint32_t v = name_[reads ? in.b : in.a];
    const auto slot = [&](std::uint32_t k) { return genField(RSI, L.regs + std::int32_t(8 * k)); };
    if (reads) {
        loadValue(v, RSI);
        if (op == Op::GenAt) {
            a_.mov32(RAX, genField(RSI, L.pcIndex));
            a_.or_(RAX, R14);
        } else {
            a_.mov(RAX, op == Op::GenGet ? slot(in.c) : genField(RSI, L.callee));
        }
        ssaDef(i, op == Op::GenAt ? kVInt | kVNotCell : 0);
        return;
    }
    loadValue(v, RSI);
    if (op == Op::GenPut) {
        loadValue(name_[in.c], RCX);
        a_.mov(slot(in.b), RCX);
    } else if (op == Op::GenEnd) {
        genEnd();
    } else if (op == Op::GenStop) {
        a_.movImm(RCX, genStopWord(in.b, in.c & 0x7FFF, (in.c & 0x8000) != 0));
        a_.mov(genField(RSI, L.pcIndex), RCX);
    } else if (op == Op::GenRun) {
        a_.movImm(RCX, L.running);
        a_.mov8(genField(RSI, L.state), RCX);
    } else {
        Label no;
        loadValue(name_[in.b], RAX);
        a_.movImm(RDX, JSValue::int32(2).bits);
        a_.movImm(RCX, 0);
        a_.cmp(RAX, RDX);
        a_.jcc(CNE, no);
        a_.movImm(RCX, 1);
        a_.bind(no);
        a_.mov8(genField(RSI, L.raw), RCX);
    }
}

/// Upvalues and boxes (borrowed reads; a store gives every live value an owner first, as the old value is let go of),
/// `ToNumeric` of a number, `!` of what has a plain truth.
bool Baseline::ssaSmall(std::uint32_t i, const ssa::Bits& liveAfter)
{
    const Ins& in = code_->code[i];
    switch (in.opcode()) {
    case Op::GetUpval:
        a_.mov(RAX, mem(R13, kFrameFn));
        a_.mov(RAX, mem(RAX, kFnUpvals + std::int32_t(8 * in.b)));
        a_.mov(RAX, mem(RAX, kBoxValue));
        ssaDef(i, 0);
        return true;
    case Op::FnBox:
        loadValue(name_[in.b], RAX);
        a_.mov(RAX, mem(RAX, kFnUpvals + std::int32_t(8 * in.c)));
        ssaDef(i, 0);
        return true;
    case Op::AwaitVal:
        loadValue(name_[in.b], RAX);
        awaitedValue(RAX);
        ssaDef(i, 0);
        return true;
    case Op::ProxyPart: case Op::TrapResult: {
        // (Neither runs script nor makes a cell. A trap's answer the target limits is checked where the code is left to.)
        const bool part = in.opcode() == Op::ProxyPart;
        if (part && in.c) {
            // Its handler or its target: two loads from the state every object of the class has.
            Label none;
            loadValue(name_[in.b], RDX);
            a_.movImm(RAX, kUndefined);
            needObject(RDX, none);  // (what comes after hears of nothing: both ways go on there)
            a_.cmpI8(mem(RDX, kHdrCls), std::uint8_t(ObjClass::Proxy));
            a_.jcc(CNE, none);
            a_.mov(RAX, mem(RDX, in.c == 1 ? kProxyHandler : kProxyTarget));
            a_.bind(none);
            ssaDef(i, 0);
            return true;
        }
        Label have;
        if (part) {
            // Its trap, where the handler's `TrapSet` says it is (`quickTrap`; what is no function goes no further).
            Label ask, ok, some;
            loadValue(name_[in.b], RDX);
            a_.movImm(RAX, kUndefined);
            needObject(RDX, have);
            a_.cmpI8(mem(RDX, kHdrCls), std::uint8_t(ObjClass::Proxy));
            a_.jcc(CNE, have);
            a_.mov(RCX, mem(RDX, kProxyTraps));
            a_.test(RCX, RCX);
            a_.jcc(CE, ask);
            a_.mov(RAX, mem(RDX, kProxyHandler));
            a_.mov32(RSI, mem(RAX, 0));
            a_.alu32(7, RSI, mem(RCX, std::int32_t(offsetof(TrapSet, shape))));
            a_.jcc(CNE, ask);
            a_.lea(RDX, mem(RCX, std::int32_t(offsetof(TrapSet, slot) + TrapSet::kGet * sizeof(TrapSet::Slot))));
            a_.cmpI8(mem(RDX, kTrapKnown), 0);
            a_.jcc(CE, ask);
            a_.mov(RSI, mem(RDX, kTrapValidity));
            a_.test(RSI, RSI);
            a_.jcc(CE, ok);
            a_.cmpI32(mem(RSI, kValidityValid), 0);
            a_.jcc(CE, ask);
            a_.bind(ok);
            a_.cmpI32(mem(RDX, std::int32_t(offsetof(TrapSet::Slot, index))), std::int32_t(VM::kMegaAbsent));
            a_.jcc(CNE, some);
            a_.movImm(RAX, kUndefined);
            a_.jmp(have);
            a_.bind(some);
            a_.mov(RDI, mem(RDX, kTrapHolder));
            slotLoad();
            a_.jmp(have);
            a_.bind(ask);
        }
        loadValue(name_[in.b], RSI);
        Label open;
        if (!part) {
            // The usual target, as `unpinned` has it: a plain object or an array with nothing that limits the answer.
            Label ask;
            a_.mov(RDX, mem(RSI, kProxyTarget));
            a_.movImm(RCX, reinterpret_cast<std::uint64_t>(vm_.global));
            a_.cmp(RDX, RCX);
            a_.jcc(CE, ask);
            a_.movzx8(RAX, mem(RDX, kHdrCls));
            a_.aluI32(4, RAX, kClassMask);
            a_.aluI32(7, RAX, std::int32_t(ObjClass::Array));
            a_.jcc(CA, ask);
            a_.testI8(mem(RDX, kHdrFlags), cellflags::kFrozen);
            a_.jcc(CNE, ask);
            a_.mov32(RAX, mem(RDX, 0));
            a_.aluI32(4, RAX, std::int32_t(kShapeIndexMask));
            a_.movImm(RCX, reinterpret_cast<std::uint64_t>(vm_.shapeTable()));
            a_.mov(RAX, mem(RCX, RAX, 8));
            a_.testI8(mem(RAX, kShapeFlags), Shape::kDictionary);
            a_.jcc(CNE, ask);
            a_.testI8(mem(RAX, kShapeMarks), Shape::kPinned);
            a_.jcc(CE, open);
            a_.bind(ask);
        }
        const std::vector<int> keep = ssaLiveRegs();
        ssaSaveRegs(keep);
        a_.mov(RDI, R12);
        a_.movImm(RDX, part ? in.c : reinterpret_cast<std::uint64_t>(code_->atoms[in.c]));
        a_.movImm(RAX, part ? reinterpret_cast<std::uint64_t>(&scriptVmSsaProxyPart) : reinterpret_cast<std::uint64_t>(&scriptVmSsaTrapOpen));
        a_.callC(RAX);
        ssaRestoreRegs(keep);
        if (part) {
            a_.bind(have);
            ssaDef(i, 0);
        } else {
            a_.test(RAX, RAX);
            a_.jcc(CE, ssaExit(i));
            a_.bind(open);
        }
        return true;
    }
    case Op::GetBox:
        if (i < boxProm_.size() && boxProm_[i]) {
            const int x = defF64Reg(i);  // (what the box holds, in its loop: `promBox_`)
            a_.movaps(x, kPromX);
            ssaDefF64(i, x);
            return true;
        }
        loadValue(name_[in.b], RAX);
        a_.mov(RAX, mem(RAX, kBoxValue));
        if (sval_[ssa_->defBase[i]].rep == kRepF64) {
            // (Of a box a loop may keep: `boxF64_`.)
            const int x = defF64Reg(i);
            unboxDouble(x, RAX, RDX, &ssaExit(i));
            ssaDefF64(i, x);
            return true;
        }
        ssaDef(i, 0);
        return true;
    case Op::PutUpval: case Op::PutBox: {
        const bool upval = in.opcode() == Op::PutUpval;
        if (!upval && i < boxProm_.size() && boxProm_[i]) {
            // In its loop (`promBox_`): unwatched, and what it held and what goes there is a number (no count, no barrier).
            loadF64(name_[in.b], kPromX, nullptr);
            loadValue(name_[in.a], RAX);
            loadValue(name_[in.b], RCX);
            a_.mov(mem(RAX, kBoxValue), RCX);
            return true;
        }
        ssaSync({}, liveAfter, std::vector<std::uint8_t>(code_->nregs, 0));
        if (ssaFailed_)
            return true;
        if (upval) {
            a_.mov(RAX, mem(R13, kFrameFn));
            a_.mov(RAX, mem(RAX, kFnUpvals + std::int32_t(8 * in.a)));
        } else {
            loadValue(name_[in.a], RAX);
        }
        boxWrite(RAX);
        epochSeen_ = false;
        loadValue(name_[in.b], RCX);
        storeBox();
        return true;
    }
    case Op::ToNumeric: {
        const std::uint32_t v = name_[in.b];
        const SVal& sv = sval_[v];
        Label& bad = ssaExit(i);
        const std::uint32_t def = ssa_->defBase[i];
        if (sval_[def].rep == kRepI32) {
            const Reg d = defI32Reg(i);
            loadI32(v, d, &bad);
            ssaDefI32(i, d);
            return true;
        }
        if (sval_[def].rep == kRepF64) {
            const int x = defF64Reg(i);
            loadF64(v, x, &bad);
            ssaDefF64(i, x);
            return true;
        }
        loadValue(v, RAX);
        if (!known(v, kVInt) && (sv.isConst || sv.rep == kRepTagged)) {
            a_.cmp(RAX, RBP);
            a_.jcc(CB, bad);
        }
        ssaDef(i, kVNotCell);
        return true;
    }
    case Op::Not: {
        const std::uint32_t v = name_[in.b];
        loadValue(v, RAX);
        Label t, f, done;
        if (known(v, kVBool)) {
            a_.aluI32(6, RAX, 1);  // true <-> false
            ssaDef(i, kVBool | kVNotCell);
            return true;
        }
        // A boolean, a number (a double too: zero and NaN are false), null, undefined, any cell.
        truth(RAX, t, f);
        a_.bind(t);
        a_.movImm(RAX, kFalse);
        a_.jmp(done);
        a_.bind(f);
        a_.movImm(RAX, kTrue);
        a_.bind(done);
        ssaDef(i, kVBool | kVNotCell);
        return true;
    }
    default:
        return false;
    }
}

}  // namespace

extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmSsaStrictEquals(std::uint64_t a, std::uint64_t b)
{
    return strictEquals(JSValue::raw(a), JSValue::raw(b)) ? 1 : 0;
}

/// 1 or 0 for `a == b` (neither an object), 2 with an exception pending.
extern "C" SCRIPT_JIT_ABI std::uint64_t scriptVmSsaLooseEquals(VM* vm, std::uint64_t a, std::uint64_t b)
{
    try {
        bool ok = true;
        const bool r = looseEquals(*vm, JSValue::raw(a), JSValue::raw(b), &ok);
        return !ok ? 2 : r ? 1 : 0;
    } catch (...) {
        pendingException = std::current_exception();
        return 2;
    }
}

namespace {

/// rax and rcx (boxed): rax becomes 1 when they are equal (`==` when `loose`, else `===`), else 0. Bits, int32s and
/// objects are decided here; the rest by the runtime, the registers kept (it runs no script: a loose compare with an
/// object leaves through `bad` first).
/// `x` (a value's register, or rax) against the int32 constant `k`: to `eq` or `ne`; the general way only for what is no number
/// in a loose comparison.
void Baseline::ssaEqualsInt(std::uint32_t i, Reg x, std::int32_t k, bool loose, Label& bad, Label& eq, Label& ne)
{
    Label notInt;
    a_.cmp(x, R14);
    a_.jcc(CB, notInt);
    a_.aluI32(7, x, k);
    a_.jcc(CE, eq);
    a_.jmp(ne);
    a_.bind(notInt);
    if (loose) {
        // Null and undefined equal no number.
        a_.mov(RDX, x);
        a_.aluI(4, RDX, -9);
        a_.cmpI(RDX, std::int32_t(kNull));
        a_.jcc(CE, ne);
        if (x != RAX)
            a_.mov(RAX, x);
        a_.movImm(RCX, kNumberTag | std::uint32_t(k));
        ssaEqualsCore(i, true, bad, eq, ne);
        return;
    }
    a_.test(x, R14);
    a_.jcc(CE, ne);  // no number
    // A double: kept unboxed as `needNumber` would.
    loadNumber(0, x, RDX);
    a_.movImm(RDX, std::uint32_t(k));
    a_.cvtsi2sd32(1, RDX);
    a_.ucomisd(0, 1);
    Label nan;
    a_.jcc(CP, nan);
    a_.jcc(CE, eq);
    a_.bind(nan);
    a_.jmp(ne);
}

void Baseline::ssaEqualsCore(std::uint32_t i, bool loose, Label& bad, Label& eq, Label& ne)
{
    Label slow, differ, notCellA;
    a_.cmp(RAX, RCX);
    a_.jcc(CNE, differ);
    // The same bits: equal, unless a double (a NaN is not itself).
    a_.cmp(RAX, RBP);
    a_.jcc(CB, eq);
    a_.cmp(RAX, R14);
    a_.jcc(CAE, eq);
    a_.jmp(slow);
    a_.bind(differ);
    a_.mov(RDX, RAX);
    a_.and_(RDX, RCX);
    a_.cmp(RDX, R14);
    a_.jcc(CAE, ne);  // two int32s
    a_.test(RAX, R15);
    a_.jcc(CNE, notCellA);
    // A is a cell.
    if (loose) {
        // An object equals no other object and neither null nor undefined; a primitive has it converted.
        Label objectA;
        a_.cmpI8(mem(RAX, kHdrKind), kObjectKind);
        a_.jcc(CE, objectA);
        a_.test(RCX, R15);
        a_.jcc(CNE, slow);
        a_.cmpI8(mem(RCX, kHdrKind), kObjectKind);
        a_.jcc(CE, bad);
        if (big_) {
            Label other;
            needBigInts(other);
            bigEqual(eq, ne, slow);
            a_.bind(other);
        }
        a_.jmp(slow);
        a_.bind(objectA);
        Label cellB;
        a_.test(RCX, R15);
        a_.jcc(CE, cellB);
        a_.mov(RDX, RCX);
        a_.aluI(4, RDX, -9);
        a_.cmpI(RDX, std::int32_t(kNull));
        a_.jcc(CE, ne);
        a_.jmp(bad);
        a_.bind(cellB);
        a_.cmpI8(mem(RCX, kHdrKind), kObjectKind);
        a_.jcc(CE, ne);
        a_.jmp(bad);
    } else {
        a_.cmpI8(mem(RAX, kHdrKind), kObjectKind);
        a_.jcc(CE, ne);
        a_.test(RCX, R15);
        a_.jcc(CNE, ne);
        a_.cmpI8(mem(RCX, kHdrKind), kObjectKind);
        a_.jcc(CE, ne);
        // A symbol is equal only to itself.
        a_.testI8(mem(RAX, 7), 0x80);
        a_.jcc(CNE, slow);
        a_.testI8(mem(RCX, 7), 0x80);
        a_.jcc(CNE, slow);
        a_.cmpI8(mem(RAX, kGcKind), std::uint8_t(detail::CellKind::Symbol));
        a_.jcc(CE, ne);
        a_.cmpI8(mem(RCX, kGcKind), std::uint8_t(detail::CellKind::Symbol));
        a_.jcc(CE, ne);
        if (big_) {
            Label other;
            needBigInts(other);
            bigEqual(eq, ne, slow);
            a_.bind(other);
        }
        a_.jmp(slow);  // two strings, two bigints
    }
    a_.bind(notCellA);
    if (loose) {
        a_.test(RCX, R15);
        a_.jcc(CNE, slow);
        a_.cmpI8(mem(RCX, kHdrKind), kObjectKind);
        a_.jcc(CNE, slow);
        a_.mov(RDX, RAX);
        a_.aluI(4, RDX, -9);
        a_.cmpI(RDX, std::int32_t(kNull));
        a_.jcc(CE, ne);
        a_.jmp(bad);
    } else {
        // A is no cell: equal only to a number of the same value (an int32 and a double).
        a_.test(RAX, R14);
        a_.jcc(CE, ne);
        a_.test(RCX, R14);
        a_.jcc(CE, ne);
        a_.jmp(slow);
    }
    a_.bind(slow);
    if (!loose) {
        // Two strings that are both in the string table are equal only as the same cell; of other lengths, not at all.
        Label call;
        a_.test(RAX, R15);
        a_.jcc(CNE, call);
        a_.test(RCX, R15);
        a_.jcc(CNE, call);
        a_.cmpI8(mem(RAX, kGcKind), std::uint8_t(detail::CellKind::String));
        a_.jcc(CNE, call);
        a_.cmpI8(mem(RCX, kGcKind), std::uint8_t(detail::CellKind::String));
        a_.jcc(CNE, call);
        a_.mov32(RDX, mem(RAX, kStrLength));
        a_.alu32(7, RDX, mem(RCX, kStrLength));
        a_.jcc(CNE, ne);
        a_.movzx8(RDX, mem(RAX, kStrInterned));
        a_.movzx8(RSI, mem(RCX, kStrInterned));
        a_.and_(RDX, RSI);
        a_.test32(RDX, RDX);
        a_.jcc(CNE, ne);
        a_.bind(call);
    }
    a_.mov(RSI, RAX);
    a_.mov(RDX, RCX);
    const std::vector<int> keep = ssaLiveRegs();
    ssaSaveRegs(keep);
    if (loose) {
        a_.mov(RDI, R12);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmSsaLooseEquals));
    } else {
        a_.mov(RDI, RSI);
        a_.mov(RSI, RDX);
        a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmSsaStrictEquals));
    }
    a_.callC(RAX);
    ssaRestoreRegs(keep);
    if (loose) {
        a_.cmpI(RAX, 2);
        a_.jcc(CE, exception(i));
    }
    a_.test32(RAX, RAX);
    a_.jcc(CNE, eq);
    a_.jmp(ne);
}

/// `typeof v`: one of the names the VM keeps (for its life, so the value is held by nothing here); a bigint or a symbol
/// leaves.
/// Whether `typeof` at `i` is taken for "number": the place has met numbers only (`CodeBlock::prof`, as `profBit` of its
/// operand) and no check of that has failed.
bool Baseline::ssaTypeofNumber(std::uint32_t i)
{
    // (Asked again when the graph is made again: the profile may have changed meanwhile, the answer must not.)
    if (typeofTaken_.size() != n_)
        typeofTaken_.assign(n_, 0);
    if (!typeofTaken_[i]) {
        bool take = false;
        if (ssaOn_ >= 2 && vm_.typeofNumbers && i < code_->prof.size() && !(code_->prof[i] & (opt::kProfFailed | opt::kProfNoSpec))) {
            const std::uint8_t p = code_->prof[i] & 11;
            take = p == 1 || p == 2 || p == 3 || vm_.typeofNumbers == 2;
        }
        typeofTaken_[i] = take ? 1 : 2;
    }
    return typeofTaken_[i] == 1;
}

/// The conditional jumps whose test is known now (two constant strings, a constant or an object made here against
/// undefined and null): the way each takes, in `ssaWay_`. True when one
/// is new.
bool Baseline::ssaDecide(const ssa::Graph& g)
{
    bool any = false;
    for (std::uint32_t b = 1; b < g.blocks.size(); ++b) {
        const ssa::Block& bl = g.blocks[b];
        if (!bl.reached || ssaWay_[b] >= 0 || bl.succs.size() != 2)
            continue;
        const Ins& in = code_->code[bl.last];
        const Op op = in.opcode();
        // A literal is what it is; any other constant (`typeof` of a number, a global, a method) has a guard.
        auto plain = [&](std::uint32_t v) {
            if (g.values[v].kind != ssa::Value::Def)
                return true;
            switch (code_->code[g.values[v].at].opcode()) {
            case Op::TypeOf: case Op::GetUpval: case Op::GetBox: case Op::GetGlobal: case Op::GetProp: return false;
            default: return true;
            }
        };
        if (op == Op::JNotPairs) {
            const std::uint8_t p = bl.last < code_->prof.size() ? code_->prof[bl.last] : 0;
            if (p != kPairsSeen && p != kOthersSeen)
                continue;
            ssaWay_[b] = p == kPairsSeen ? 0 : 1;
            ssaGuessed_[b] = 1;
            any = true;
            continue;
        }
        if (op == Op::JNotArrayIter) {
            // (The slow way takes the same values: what it reads is kept for it.)
            if ((bl.last < code_->prof.size() && (code_->prof[bl.last] & opt::kProfFailed)) || !arrayIterationProtosIntact(vm_) ||
                vm_.arrayIterationEpoch != vm_.globalEpoch)
                continue;
            ssaWay_[b] = 0;
            ssaGuessed_[b] = 1;
            any = true;
            continue;
        }
        if (op == Op::JNotScriptFn || op == Op::JNotPlainIter) {
            // A `for...of` that has met no iterator of a program's: the way that takes any (`IterNext` there tells an array by
            // itself, and leaves when it is none; `IterInit` likewise).
            const std::uint32_t next = std::uint32_t(opt::jumpTarget(*code_, bl.last));
            auto noted = [&](std::uint32_t j) { return j < code_->prof.size() && (code_->prof[j] & opt::kProfFailed); };
            if (noted(bl.last) || noted(next))
                continue;
            ssaWay_[b] = 1;
            any = true;
            continue;
        }
        if (op == Op::JUndefined || op == Op::JNotUndefined || op == Op::JNullish || op == Op::JNotNullish) {
            const std::uint32_t v = bl.nameOut[in.a];
            if (v == ssa::kNone || (!sval_[v].isConst && !ssaMadeObject(g, v)))
                continue;
            const JSValue k = sval_[v].isConst ? JSValue::raw(sval_[v].bits) : JSValue::boolean(true);
            const bool is = op == Op::JUndefined || op == Op::JNotUndefined ? k.isUndefined() : k.isNullish();
            ssaWay_[b] = is == (op == Op::JUndefined || op == Op::JNullish) ? 1 : 0;
            ssaGuessed_[b] = !plain(v);
            any = true;
            continue;
        }
        if (op != Op::JStrictEq && op != Op::JStrictNe && op != Op::JEq && op != Op::JNe)
            continue;
        bool same;
        if (!ssaConstStrings(bl.nameOut[in.a], bl.nameOut[in.b], &same))
            continue;
        ssaWay_[b] = same == (op == Op::JStrictEq || op == Op::JEq) ? 1 : 0;
        // A literal is what it is; any other constant (`typeof` of a number, a global, a method) has a guard.
        auto literal = [&](std::uint32_t v) {
            return g.values[v].kind == ssa::Value::Def && code_->code[g.values[v].at].opcode() == Op::LoadK;
        };
        ssaGuessed_[b] = !literal(bl.nameOut[in.a]) || !literal(bl.nameOut[in.b]);
        any = true;
    }
    return any;
}

/// The check of such a `typeof`: its operand is a number (an int32 where the place has met those only, which later uses
/// then know), or the code leaves. The result is a constant and takes no code.
void Baseline::ssaTypeofGuard(std::uint32_t i)
{
    const std::uint32_t v = name_[code_->code[i].b];
    const SVal& s = sval_[v];
    if (s.isConst) {
        if (!JSValue::raw(s.bits).isNumber())
            a_.jmp(ssaExit(i));
        return;
    }
    if (s.rep != kRepTagged || known(v, kVInt))
        return;
    Label& bad = ssaExit(i);
    const Reg x = valueReg(v);
    if ((code_->prof[i] & 11) == 1) {
        a_.cmp(x, R14);
        a_.jcc(CB, bad);
        ssaKnow(v, std::uint8_t(kVInt | kVNotCell));
    } else {
        a_.cmp(x, RBP);
        a_.jcc(CB, bad);
        ssaKnow(v, kVNotCell);
    }
}

/// Two constant strings: whether they are the same text, which is what `===` and `==` say of them.
bool Baseline::ssaStringConst(std::uint32_t v) const
{
    return v != ssa::kNone && sval_[v].isConst && isString(JSValue::raw(sval_[v].bits));
}

/// `v === "text"` with the text a constant and `v` in rax: the same cell is equal; what is no string, or a string of
/// another length, or one in the string table when the constant is there as well, differs. Only a string of that
/// length that is somewhere else is compared.
void Baseline::ssaEqualsString(std::uint32_t i, JSValue k, Label& eq, Label& ne, std::uint32_t other)
{
    (void)i;
    const StringCell* text = asString(k);
    a_.movImm(RCX, k.bits);
    a_.cmp(RAX, RCX);
    a_.jcc(CE, eq);
    // A character read in place (`s[i]`, `ssaStringRead`) is the string the VM keeps for it; `k`, one character, is that
    // string too: any other is another character.
    if (other != ssa::kNone && !sval_[other].isConst && ssa_->values[other].kind == ssa::Value::Def) {
        const std::uint32_t at = ssa_->values[other].at;
        if (native_[at] && ssaStringSite(at) && !ssaPrivateSite(at) && text->length == 1 && !(text->bits & StringCell::kRope)) {
            const char16_t unit = const_cast<StringCell*>(text)->text()[0];
            if (unit < 256) {
                ssaSmallStrings();
                if (vm_.smallStrings[unit].bits == k.bits) {
                    a_.jmp(ne);
                    return;
                }
            }
        }
    }
    a_.test(RAX, R15);
    a_.jcc(CNE, ne);
    a_.testI8(mem(RAX, 7), 0x80);
    a_.jcc(CNE, ne);
    a_.cmpI8(mem(RAX, kGcKind), std::uint8_t(detail::CellKind::String));
    a_.jcc(CNE, ne);
    a_.cmpI32(mem(RAX, kStrLength), std::int32_t(text->length));
    a_.jcc(CNE, ne);
    if (text->interned) {
        a_.cmpI8(mem(RAX, kStrInterned), 0);
        a_.jcc(CNE, ne);
    }
    if (text->length >= 1 && text->length <= 4 && !(text->bits & StringCell::kRope)) {
        // A short text: a string with its units after the cell compared with it here, two or four units at once.
        const StringView t = const_cast<StringCell*>(text)->text();
        std::uint64_t units = 0;
        for (std::size_t u = 0; u < t.size(); ++u)
            units |= std::uint64_t(std::uint16_t(t[u])) << (16 * u);
        Label outOfLine;
        a_.testI8(mem(RAX, kStrBits), StringCell::kOutOfLine);
        a_.jcc(CNE, outOfLine);
        switch (t.size()) {
        case 1: a_.cmpI16(mem(RAX, kStrChars), std::uint16_t(units)); break;
        case 2: a_.cmpI32(mem(RAX, kStrChars), std::int32_t(std::uint32_t(units))); break;
        case 3:
            a_.cmpI32(mem(RAX, kStrChars), std::int32_t(std::uint32_t(units)));
            a_.jcc(CNE, ne);
            a_.cmpI16(mem(RAX, kStrChars + 4), std::uint16_t(units >> 32));
            break;
        default:
            a_.mov(RDX, mem(RAX, kStrChars));
            a_.movImm(RSI, units);
            a_.cmp(RDX, RSI);
            break;
        }
        a_.jcc(CE, eq);
        a_.jmp(ne);
        a_.bind(outOfLine);
    }
    a_.mov(RSI, RAX);
    a_.mov(RDX, RCX);
    const std::vector<int> keep = ssaLiveRegs();
    ssaSaveRegs(keep);
    a_.mov(RDI, RSI);
    a_.mov(RSI, RDX);
    a_.movImm(RAX, reinterpret_cast<std::uint64_t>(&scriptVmSsaStrictEquals));
    a_.callC(RAX);
    ssaRestoreRegs(keep);
    a_.test32(RAX, RAX);
    a_.jcc(CNE, eq);
    a_.jmp(ne);
}

bool Baseline::ssaConstStrings(std::uint32_t va, std::uint32_t vb, bool* same) const
{
    if (va == ssa::kNone || vb == ssa::kNone || !sval_[va].isConst || !sval_[vb].isConst)
        return false;
    const JSValue a = JSValue::raw(sval_[va].bits), b = JSValue::raw(sval_[vb].bits);
    if (!isString(a) || !isString(b))
        return false;
    *same = a.bits == b.bits || asString(a)->text() == asString(b)->text();
    return true;
}

bool Baseline::ssaTypeOf(std::uint32_t i)
{
    const Ins& in = code_->code[i];
    std::uint64_t names[8];
    for (unsigned k = 0; k < 8; ++k) {
        const JSValue n = vm_.typeofName(k);
        names[k] = n.bits;
        vm::release(n);
    }
    Label& bad = ssaExit(i);
    Label number, undef, object, boolean, string, function, cell, done, notObject;
    loadValue(name_[in.b], RAX);
    a_.cmp(RAX, RBP);
    a_.jcc(CAE, number);
    a_.test(RAX, R15);
    a_.jcc(CE, cell);
    a_.cmpI(RAX, std::int32_t(kNull));
    a_.jcc(CE, object);
    a_.mov(RDX, RAX);
    a_.aluI(4, RDX, -2);
    a_.cmpI(RDX, std::int32_t(kFalse));
    a_.jcc(CE, boolean);
    a_.jmp(undef);
    a_.bind(cell);
    a_.cmpI8(mem(RAX, kHdrKind), kObjectKind);
    a_.jcc(CNE, notObject);
    a_.cmpI8(mem(RAX, kHdrCls), std::uint8_t(ObjClass::Function));
    a_.jcc(CE, function);
    a_.jmp(object);
    a_.bind(notObject);
    a_.testI8(mem(RAX, 7), 0x80);
    a_.jcc(CNE, bad);
    a_.cmpI8(mem(RAX, kGcKind), std::uint8_t(detail::CellKind::String));
    a_.jcc(CNE, bad);
    a_.bind(string);
    a_.movImm(RAX, names[4]);
    a_.jmp(done);
    const std::pair<Label*, unsigned> cases[] = {{&undef, 0}, {&object, 1}, {&boolean, 2}, {&number, 3}, {&function, 7}};
    for (const auto& [l, k] : cases) {
        a_.bind(*l);
        a_.movImm(RAX, names[k]);
        a_.jmp(done);
    }
    a_.bind(done);
    ssaDef(i, 0);
    return true;
}
