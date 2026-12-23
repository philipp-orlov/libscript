// @checkJs: true
// @filename: a.js
/** @param {string} x */
export function f(x) { return x.length; }
export const o = { k: 1 };
export default class { m() { return 1; } }
/** @typedef {{ a: number }} T */
export { o as p };
// @filename: b.js
import D, { f, o, p, q } from "./a";
import * as ns from "./a";
/** @import { T } from "./a" */
f(1).foo;
o.k.foo;
p.k = "x";
new D().m().foo;
ns.f("a").foo;
ns.zz;
/** @type {import("./a").T} */
const t = { a: "x" };
/** @type {T} */
const u = { a: "y" };
/** @type {import("./a").Missing} */
const v = 1;
// @filename: c.ts
import D, { f, T } from "./a";
f(1);
const t: T = { a: "x" };
new D().m().foo;
