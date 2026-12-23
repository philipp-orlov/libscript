namespace A { export const x = 1; const hidden = 2; export namespace B.C { export type T = string; export class K { } export const y = "a"; } export import D = B.C; import E = B; export let z: E.C.T = 1; }
A.x.foo;
A.hidden;
A.B.C.y.foo;
let t: A.B.C.T = 1;
let u: A.D.K = new A.D.K();
u.foo;
A.E;
import F = A.B;
F.C.y.foo;
import G = A.Q;
import H = A.x;
H.foo;
import I = A.D.T;
let i: I = 1;
A.x = 2;
let j: A;
A.z.foo;
let k: A.x;
A.B.C.T;
namespace M { export interface I { a: 1 } } M;
let m: M.I = { a: 2 };
const n = M;
namespace O { export declare const p: number; declare function q(): void; q(); } O.p.foo;
namespace P { export default 1; export * from "x"; import x from "y"; export { x }; }
