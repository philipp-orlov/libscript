// @checkJs: true
/** @enum {number} */ const E = { A: 1, B: "x", C: 3 };
/** @type {E} */ let e = "a"; E.A.foo; E.D;
/** @readonly */ const R = { a: 1 }; R.a = 2;
class K { /** @readonly */ r = 1; /** @private */ p = 1; /** @protected */ q = 1; /** @public @type {string} */ s = 1; /** @override */ t = 1; /** @type {number} */ u; m() { this.r = 2; } } const k = new K(); k.r = 1; k.p; k.q; k.u.foo;
/** @const */ const c = 1; c.foo; /** @type {const} */ const d = "a"; const f = /** @type {const} */ (["a", 1]); f.foo; const g = /** @type {string} */ (1); const h = /** @type {string} */ (/** @type {unknown} */ (1)); h.foo; const i = /** @satisfies {{ a: number }} */ ({ a: "x" });
/** @deprecated */ function old() { } old(); /** @author me @version 1 */ let j; /** @see {K} */ let l = 1; l.foo;
