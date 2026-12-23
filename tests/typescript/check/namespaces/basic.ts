namespace A {
  export const x = 1;
  const hidden = 2;
  export interface I { a: number }
  export type T = I["a"];
  export class C { static s = hidden; }
  export function f(): I { return { a: "s" }; }
  export namespace Inner { export const deep = x + hidden; }
  let notExported: C;
}
A.x.foo; A.hidden; A.Inner.deep.foo; A.notExported;
const i: A.I = { b: 1 };
let t: A.T = "s"; let u: A.Missing; let v: A; let w: B.C; let z: A.Inner.Q;
A = 1; A();
namespace A { export const y = x; y.foo; hidden; }
namespace A.Inner.Sub { export type Z = 1; }
const q: A.Inner.Sub.Z = 2;
import Alias = A.Inner; Alias.deep.foo; import Bad = A.Nope; import BadT = Nothing.X;
namespace Empty { export interface X {} } Empty; const e = Empty.X;
module Old { export const o = 1; }
