// @module: esnext
// @filename: a.ts
export const x = 1;
export function f() {}
export class C { p = 1 }
export type T = { t: 1 };
export interface I { i: 1 }
export default function def(a: number) { return a; }
export { x as y, f as "string name" }; const priv = 1; export enum E { A }
export * as self from "./a";
// @filename: b.ts
import def, { x, y as z, type T, I, C } from "./a";
import * as ns from "./a";
import type { C as CT } from "./a";
import type D from "./a";
import { priv, missing, X } from "./a";
import { "string name" as sn } from "./a";
import "./a";
import "./none";
import nope from "./none2";
x.foo;
z.foo;
def("s");
ns.x.foo;
ns.default(1).foo;
ns.priv;
new ns.C().p.foo;
const t: T = { t: 2 };
const i: I = { i: 2 };
new CT();
const c: CT = new C();
D(1);
x = 2;
ns.x = 2;
ns = 1;
delete ns.x;
T;
new I();
ns.T;
let q: ns.T = { t: 1 };
let r: ns.Z;
sn(1);
ns.self.self.x.foo;
import { x } from "./a";
const def = 1;
// @filename: c.ts
import { default as d, x as x1, x as x2 } from "./a";
import dd, * as all from "./a";
d(true);
dd(false);
all.E.A.foo;
import {} from "./a";
import { E, } from "./a";
const e: E.A = 1;
import a, { b } from "./b";
