declare namespace A.B { const x: 1; function f(): void; class K { m(): 1 } type T = K; namespace C { const y: 2; } export { x as z }; } A.B.x.foo;
A.B.f().foo;
new A.B.K().m().foo;
A.B.C.y.foo;
A.B.z.foo;
let t: A.B.T = 1;
A.B.C.zz;
namespace D { export namespace E { export interface I { a: 1 } } export type J = E.I; const p: E.I = { a: 2 }; export abstract class Q { abstract r(): void } }
const i: D.E.I = { a: 3 };
D.E;
new D.Q();
class S extends D.Q { }
declare namespace G { let a: 1, b: 2; export import H = A.B; } G.a.foo;
G.H.x.foo;
G.b = 3;
export namespace X { }
declare module Y { }
namespace await { }
namespace Z { export = 1; }
