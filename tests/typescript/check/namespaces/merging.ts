function f(x: number) { return x + f.extra; }
namespace f { export const extra = 1; const priv = 2; }
f(1).toFixed(); f.extra.foo; f.priv;
class C { static a = 1; m(): C.Opt { return { o: 1 }; } }
namespace C { export interface Opt { o: string } export const a = 2; export const b = 3; }
C.b.foo; new C().m().o.length;
enum E { X } namespace E { export function parse(s: string): E { return "x"; } }
E.parse("a").toFixed(); E.X; E.Y;
namespace Before { export const z = 1; }
class Before {}
namespace Before2 { export const z = 1; }
function Before2() {}
interface I { a: 1 } namespace I { export const v = 1; }
const i: I = { a: 2 }; I.v.foo;
let L = 1; namespace L { export const x = 1; }
namespace TypeOnly { export type T = 1; } const TypeOnly = 2;
