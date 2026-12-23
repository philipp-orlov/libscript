// @checkJs: true
/**
 * @param {Object} opts
 * @param {string} opts.name
 * @param {number} [opts.age]
 * @param {number} [opts.size=5]
 * @param {string[]} [list]
 */
function f(opts, list) { opts.name.foo; opts.age.foo; opts.size.foo; list.foo; opts.zip; }
f({ name: 1 }); f({}); f({ name: "a", age: "x" }, [1]); f();
/** @param {{ a: string, b?: number }} p @returns {p is { a: "x" }} */ function g(p) { return p.a === "x"; }
/** @param {number=} a @param {?string} b @param {!Date} c @param {*} d @param {?} e */ function h(a, b, c, d, e) { a.foo; b.foo; c.foo; d.foo; e.foo; }
/** @param {string|number} a */ function i(a) { if (typeof a === "string") a.foo; else a.foo; }
/** @param {Array<string>} a
 * @param {Array.<number>} b
 * @param {Object.<string, number>} c
 * @param {Object<string, boolean>} d
 * @param {Promise} e
 * @param {Function} f2
 * @param {Array} g2 */
function j(a, b, c, d, e, f2, g2) { a[0].foo; b[0].foo; c.x.foo; d.x.foo; e.then(x => x.foo); f2(); g2[0].foo; }
/** @param {string} wrong */ function k(right) { }
/** @param {string} a
 * @param {number} a2 */ const l = (a, b) => { a.foo; b.foo; };
/** @this {{ q: number }} */ function m() { this.q.foo; } m();
