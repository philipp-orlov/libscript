// @filename: a.ts
export class C { static s = 1; a = 1; }
export type T = 1;
export enum E { x }
export namespace N { export const v = 1; export type U = 2; }
// @filename: b.ts
import type { C, T, E } from "./a";
import { type C as D, type N } from "./a";
import type * as ns from "./a";
import type Def from "./a";
new C();
C.s;
let c: C;
c!.a.foo;
let t: T = 2;
E.x;
let e: E.x;
class X extends C { }
class Y implements D { a = "x"; }
new D();
N.v;
let u: N.U = 1;
ns.C;
let nc: ns.C;
typeof C;
let tc: typeof C;
tc!.s.foo;
interface Z extends C { }
export { C };
export default D;
export { type T as T2, E as E2 };
// @filename: c.ts
import { C, T2, E2 } from "./b"; new C(); T2; E2.x; import d from "./b"; new d(); export type { C } from "./a"; new C();
