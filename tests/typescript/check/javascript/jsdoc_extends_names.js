// @checkJs: true
/** @template T */
class Base { /** @param {T} v */ constructor(v) { this.v = v; } }
class Other { }
const w = { Base, Other, P: class { } };
function mk() { return Other; }
/** @extends {Array<number>} */
class X0 extends v { }
/** @extends {v} */
class X1 extends v { }
/** @extends {Base<number>} */
class X2 extends (Base) { }
/** @extends {Base<number>} */
class X3 extends ((Base)) { }
/** @extends {Other} */
class X4 extends (Base) { }
/** @extends {Base<number>} */
class X5 extends w.Base { }
/** @extends {w.Base<number>} */
class X6 extends Base { }
/** @extends {x.Base<number>} */
class X7 extends Base { }
/** @extends {Q<1>} */
class X8 extends any { }
/** @extends {Array} */
class X9 extends w.v { }
/** @extends {Other} */
class X10 extends w.P { }
/** @extends {Q} */
class X11 extends w.Other { }
/** @extends {Other} */
class X12 extends v() { }
/** @extends {Q} */
class X13 extends v() { }
/** @extends {Base<number, string>} */
class X14 extends Base { }
/** @extends {Base<Zz>} */
class X15 extends v { }
/** @extends {Array<Zz>} */
class X16 extends Other { }
/** @extends {Other} */
class X17 extends mk() { }
/** @extends {Base<1>} */
class X18 extends mk() { }
/** @extends {Other} */
class X19 extends (w).Other { }
/** @extends {Other} */
class X20 extends mk().Other { }
/** @extends {Base<1>} */
class X21 extends (w).Base { }
/** @extends {Array<1>} */
class X22 extends (Array) { }
/** @extends {Map<1>} */
class X23 extends Map { }
/** @extends {globalThis.Map<1,2>} */
class X24 extends globalThis.Map { }
/** @extends {Object} */
class X25 extends Object { }
/** @extends {Base<1>} */
class X26 extends w["Base"] { }
/** @extends {Base<string>} */
class X27 extends Base2 { }
/** @extends {T} */
class X28 extends Base { }
/** @extends {Array<1>} */
class X29 extends (Base) { }
/** @extends {Base<1>} */
class X30 extends (Other) { }
/** @extends {Array<1>} */
class X31 extends w["Base"] { }
/** @extends {Array<1>} */
class X32 extends (w).Base { }
/** @extends {x.Base<1>} */
class X33 extends (Base) { }
/** @extends {x.Base<1>} */
class X34 extends (w).Base { }
/** @extends {x.Base<1>} */
class X35 extends (x).Base { }
/** @extends {x.Base<1>} */
class X36 extends w["Base"] { }
/** @extends {x.Base<1>} */
class X37 extends mk() { }
/** @extends {Array<1>} */
class X38 extends (w.Base) { }
/** @extends {Array<1>} */
class X39 extends w.w.Base { }
/** @extends {w["Base"]<1>} */
class X40 extends w.Base { }
/** @extends {Array<1>} */
class X41 extends mk { }
/** @extends {zz.Base<1>} */
class X42 extends (w).Base { }
/** @extends {zz<1>} */
class X43 extends (w).Base { }
/** @extends {zz} */
class X44 extends (Other) { }
/** @extends {zz} */
class X45 extends w.Other { }
/** @extends {zz} */
class X46 extends (w).Other { }
/** @extends {zz} */
class X47 extends mk() { }
/** @extends {Base} */
class X48 extends (Other) { }
/** @extends {Array<1>} */
class X49 extends mk() { }
/** @extends {zz<1>} */
class X50 extends (Array) { }
/** @extends {zz<1>} */
class X51 extends Array { }
/** @extends {Array<zz>} */
class X52 extends (Base) { }
