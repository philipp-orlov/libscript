function f(x: number) { return f.count + x; }
namespace f { export let count = 1; export type Opt = { a: 1 }; } f.count.foo;
f(1).foo;
const o: f.Opt = { a: 2 };
f.nope;
class C { static a = 1; m() { return C.b.foo; } }
namespace C { export const b = "x"; export interface I { } export class Inner { } } C.a.foo;
C.b.foo;
new C.Inner().foo;
class D { static x = 1; }
namespace D { export const x = 2; }
enum E { a = 1 }
namespace E { export function parse(s: string): E { return s; } } E.parse("a").foo;
E.a.foo;
E.c;
namespace G { export const x = 1; }
namespace G { export const y = x; export const x = 2; } G.y.foo;
namespace H { x; }
class H { }
namespace I2 { export const a = 1; }
class I2 { }
namespace J { export type T = 1; }
const J = 1;
namespace K { export const a = 1; }
const K = 1;
namespace L { const p = 1; }
namespace L { p; }
