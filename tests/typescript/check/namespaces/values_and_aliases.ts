namespace A {
  const hidden = 1;
  export const shown = hidden + 1;
  export function f(x: Inner) { return x.v; }
  export interface Inner { v: string }
  export namespace Deep { export const d = shown; export type T = Inner["v"]; }
  interface Private { p: 1 }
  export const leak: Private = { p: 1 };
}
A.hidden;
A.shown.foo;
A.f({ v: 1 });
A.f({ v: "x" }).foo;
let p: A.Private;
A.leak.p.foo;
import D = A.Deep;
import M = A.Missing;
import V = A.shown;
D.d.foo;
V.foo;
let t: D.T = 1;
let bad: D;
let v: V;
const copy = A;
copy.f({ v: "x" });
let u: copy.Inner;
A = 1;
A.shown = 3;
new A();
A();
