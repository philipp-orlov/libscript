// @checkJs: true
/** @template T */
class Base { /** @param {T} v */ constructor(v) { this.v = v; } }
/** @extends {Base<number>} */
class A extends Base { m() { this.v.zz; } }
/** @extends Base<string> */
class B extends Base { m() { this.v.zz; } }
/** @extends {Other<number>} */
class C extends Base { m() { this.v.zz; } }
/** @augments {Base<number, string>} */
class D extends Base { m() { this.v.zz; } }
/** @extends {Base} */
class E extends Base { m() { this.v.zz; } }
class F extends Base { m() { this.v.zz; } }
/** @extends {Array<number>} */
class G extends Array { m() { this[0].zz; } }
/** @extends {Base<number>} */
class H { }
/** @implements {Base<number>} */
class I { }
/** @implements {Iface} */
class J { }
/** @typedef {{ a: number }} Iface */
/** @implements {Iface} @extends {Base<Iface>} */
class K extends Base { constructor() { super(1); } }
/** @extends {Base<Iface>} */ const L = class extends Base { m() { this.v.zz; } };
/** @extends {Base<number>} @extends {Base<string>} */ class M extends Base {}
/** @extends */ class N extends Base {}
/** @extends {Base<number>} */ function notClass() {}
