// @checkJs: true
/** @typedef {(x: number) => string} Fn */
const o = {
  /** @type {number} */
  c: "s",
  /** @type {Fn} */
  n: (x) => { x.zz; return 1; },
  /** @type {Fn} */
  m(x) { x.zz; return 1; },
  /** @type {Fn} */
  f: function (x, y) { return ""; },
  /** @type {number} */
  "str": "s",
  /** @type {number} */
  1: "s",
  /** @type {string[]} */
  arr: [],
  /** @type {{ a: number }} */
  nested: { a: "s", b: 1 },
  /** @type {number | string} */
  un: 1,
  /** @type {any} */
  an: 1,
  /** @type {Missing} */
  mi: 1,
};
/** @type {number} */
const c = 1;
const p = {
  /** @type {string} */
  c,
  /** @param {number} a */
  h: a => { a.zz; },
  /** @param {number} a @returns {string} */
  k: function (a) { return a; },
  /** @template T @param {T} a @returns {T} */
  t: (a) => a,
  /**
   * @type {string}
   */
  ["comp" + 1]: 1,
};
o.c.zz; o.n.zz; o.n("s").zz; o.m("s"); o.f(1); o.str.zz; o[1].zz; o.arr.zz; o.nested.zz; o.un.zz; o.an.zz; p.c.zz; p.h("s"); p.k("s").zz; p.t(1).zz;
/** @type {{ c: string }} */
const ctx = {
  /** @type {number} */
  c: 1,
};
