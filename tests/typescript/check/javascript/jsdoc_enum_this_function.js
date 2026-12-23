// @checkJs: true
/** @enum {number} */ const E = { a: 1, b: "s", c: 3 };
/** @type {E} */ let e = "x"; E.a.zz; E.d;
/** @enum {string} */ const F = { a: "x" }; /** @param {F} f */ function ff(f) { f.zz; } ff(F.a); ff(1);
/** @enum */ const G = { a: 1 }; /** @type {G} */ let g = "s";
/** @enum {number} */ var H = {}; H.x = 1;
/** @this {{ a: number }} */ function t() { this.a.zz; this.b; } t(); t.call({ a: 1 }); t.call({});
/** @this {Date} @param {number} x */ function t2(x) { this.zz; return x; }
const o = { a: 1, /** @this {{ q: string }} */ m() { this.q.zz; } }; o.m();
class K { /** @this {string} */ m() { this.zz; } } new K().m();
/** @this {number} */ const ar = () => { this; };
/** @type {function(this: string, number): void} */ const fn = function (x) { this.zz; x.zz; };
/** @type {function(new: Date, number)} */ let ctor;
/** @type {function(string, ...number): boolean} */ let vf; vf("s", 1, "x"); vf = (a, ...b) => { a.zz; b.zz; return 1; };
/** @type {function()} */ let v0 = () => 1; v0().zz;
