// @checkJs: true
/** @satisfies {{ a: number }} */ const a = { a: "x" };
const b = /** @satisfies {{ a: number }} */ ({ a: 1, b: 2 });
/** @satisfies {number} */ const c = "s";
/** @satisfies {{ a: number }} */ let d;
/** @type {{ a: number }} @satisfies {{ a: number }} */ const e = { a: 1 };
const f = /** @satisfies {number} */ ("x");
const o = { /** @satisfies {number} */ p: "x", /** @satisfies {(x: number) => void} */ m(x) { x.zz; } };
class K { /** @satisfies {number} */ p = "s"; }
/** @satisfies {(x: number) => void} */ const g = (x) => { x.zz; };
/** @satisfies {number} */ function h() {}
/** @satisfies {Record<string, number>} */ const i = { a: 1 }; i.zz; i.a.zz;
/** @satisfies {{ a: number }} @satisfies {{ b: number }} */ const j = { a: 1 };
/** @satisfies */ const k = 1;
/** @param {number} x @satisfies {string} */ const l = (x) => x;
let m; /** @satisfies {number} */ m = "s"; m.zz;
export const n = /** @satisfies {{ q: 1 }} */ ({ q: 1 }); n.q.zz;
