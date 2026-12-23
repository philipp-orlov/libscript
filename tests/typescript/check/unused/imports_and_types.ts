// @noUnusedLocals: true
// @filename: a.ts
export const a = 1, b = 2; export type T = 1; export default 1; export class K { }
// @filename: b.ts
import d, { a, b as bb, type T } from "./a";
import * as ns from "./a";
import type { T as T2, K } from "./a";
import dd, { a as a2 } from "./a";
import "./a";
a2.toFixed();
let k: K;
type Local = 1;
interface Unused { u: Unused }
class C { private x = 1; #y = 2; private m() { } private static s = 1; private get g() { return 1; } constructor(private p: 1, public q: 2) { } }
enum E { a }
namespace N { const inner = 1; export const outer = 2; }
function f() { f(); }
const { p, ...rest } = { p: 1, q: 2 };
const [x, , y] = [1, 2, 3];
for (const i of [1]) { }
for (const j in {}) { }
for (let q = 0; ;) { }
let w = 1;
w = 2;
w++;
const _u = 1;
const [_v, z] = [1, 2];
try { } catch (e) { }
type G<A, B> = A;
function g<X>(this: number, u: X) { let r; r = 1; }
export { };
import eq = ns.a;
export const h = function named() { };
export class D2<U> { private r = 1; f() { this.r = 2; } }
