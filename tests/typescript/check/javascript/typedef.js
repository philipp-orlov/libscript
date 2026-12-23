// @checkJs: true
/** @typedef {{ x: number, y?: string }} Point */
/**
 * @typedef {Object} User
 * @property {string} name the name
 * @property {number} [age]
 * @prop {Point} at
 */
/** @typedef {"a" | "b"} Letter */
/** @callback Cb @param {string} s @param {number} [n] @returns {boolean} */
/** @type {User} */ const u = { name: 1, at: { x: "s" } }; u.age.toFixed(); u.nope;
/** @type {Letter} */ let l = "c"; /** @type {Cb} */ const cb = (s, n) => { s.foo; n.toFixed(); return 1; };
/** @template T @typedef {{ v: T }} Box */ /** @type {Box<string>} */ const b = { v: 1 };
/** @type {Box} */ const b2 = { v: 1 };
/** @typedef Named @type {{ q: 1 }} */ /** @type {Named} */ const nm = { q: 2 };
/** @typedef {number} Dup */ /** @typedef {string} Dup */ /** @enum {number} */ const E = { A: 1, B: "x" };
/** @type {E} */ let e = "s";
