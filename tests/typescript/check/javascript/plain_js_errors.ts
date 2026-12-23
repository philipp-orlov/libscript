// @allowJs: true
// @filename: syn.js
let a = 1; let a = 2; const c1 = 1; c1 = 2; const { d } = {}; class Dup {} class Dup {}
class K { constructor() {} constructor() {} get x() {} get x() {} static prototype = 1; m() {} m() {} #a; #a; }
class L extends K { constructor() { this.a = 1; } } super.x; new.target; this.#q;
break; label: label: ; function f() { arguments = 1; eval = 2; } { function f() {} } function f() {}
for (let x of []) { var x; } switch (1) { default: default: } continue; ({ a: 1, a: 2, get b() { return 1; }, b: 2, __proto__: 1, __proto__: 2 });
delete a; var undefined = 1; try { } catch (e) { let e; } function g(p, p) {} function g2({ p }, p) {} const g3 = (p, p) => 1;
export const z = 1; export { z }; export default 1; export default 2; import.meta; await 1; enum1; ({ x = 1 }); [a, b] = 1; async () => { for await (const q of 1) { } }; function* gg() { yield* 1; }
if (1) function h() {} else { } import { nope } from "./use"; import * as ns from "./missing"; export { nothing }; export { q } from "./missing2"; export * from "./missing3";
// @filename: script.js
"use strict"; var public = 1; let implements = 2; delete x; function s(eval) {} with (a) { } interface = 1; let let1 = 1; return; 
// @filename: sloppy.js
var public = 1; delete x; function s(a, a) {} with (a) { }
// @filename: check.js
// @ts-check
let a1 = 1; a1.zz; function g(x) {}
// @filename: later.js
let first = 1;
// @ts-check
first.zz;
// @filename: block.js
/* @ts-check */
let b1 = 1; b1.zz;
// @filename: block2.js
/** @ts-check */
let b2 = 1; b2.zz;
// @filename: use.ts
import * as p from "./exp.js"; p.a.zz; p.b.zz; p.f(1, 2, 3); p.f("s"); p.nope; new p.C().m().zz;
// @filename: exp.js
export let a = 1; export const b = { x: 1 }; /** @param {number} x */ export function f(x) { return x; } export class C { m() { return "s"; } }
missing2(); a = "s";
