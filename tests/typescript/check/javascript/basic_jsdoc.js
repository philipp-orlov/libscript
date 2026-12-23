// @checkJs: true
/** @type {number} */
let n = "s";
/** @type {string[]} */ const arr = [1];
/** @type {Array<string>} */ const arr2 = [1];
/** @type {{ a: number, b?: string }} */ const o = { a: "x" };
/** @type {?string} */ let ns = null; ns = 1;
/** @type {!string} */ let nn = null;
/** @type {string=} */ let os = undefined;
/** @type {*} */ let any = 1; any.foo.bar;
/** @type {?} */ let unk = 1; unk.foo;
/** @type {function(string, number): boolean} */ const f = (a, b) => a.foo;
/** @type {(a: string) => number} */ const g = a => a;
/** @type {Object<string, number>} */ const rec = { a: "s" };
/** @type {Object.<string, number>} */ const rec2 = { a: "s" };
/** @type {Object} */ const obj = {}; obj.foo;
/** @type {Missing} */ let m;
/** @type {"a" | 'b'} */ let u = "c";
const cast = /** @type {number} */ (/** @type {unknown} */ ("s")); cast.foo;
const bad = /** @type {number} */ ("s");
const c = /** @type {const} */ ({ a: 1 }); c.a = 2;
