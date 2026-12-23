// @filename: a.ts
export const v = 1;
export type T = string;
export namespace N { export type U = 1; export const w = 2; }
export enum E { a }
// @filename: main.ts
import * as ns from "./a";
const { v, z } = ns;
v.foo;
type K = keyof typeof ns;
const k: K = "q";
let t: ns.T = 1;
let u: ns.N.U = 2;
ns.N.w.foo;
ns["v"].foo;
ns["q"];
for (const x in ns) { } Object.keys(ns).foo;
ns.E.a.foo;
let e: ns.E = "a";
let m: typeof ns = ns;
m.v = 1;
function f(x: typeof import("./a")) { x.v.foo; } f({ v: 1 });
let bad: ns;
new ns.T();
ns.N.U;
