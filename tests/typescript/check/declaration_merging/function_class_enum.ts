function f() { }
namespace f { export const a = 1; }
namespace f { export const b = a; } f.a.foo;
f.b.foo;
f.c;
enum E { a }
enum E { b = 1, c } E.a.foo;
E.b.foo;
E.c.foo;
const e: E = 5;
namespace E { export const z = 1; } E.z.foo;
enum G { a }
enum G { b }
class C { static s = 1; }
namespace C { export type T = 1; export let s2 = "x"; } C.s.foo;
C.s2.foo;
let t: C.T = 2;
namespace H { export const x = 1; }
interface H { y: 1 } H.x.foo;
const h: H = { y: 2 };
type I = 1;
namespace I { }
type J = 1;
namespace J { export const j = 1; }
let j: J = 2;
J.j.foo;
var v = 1;
namespace v { export type T = 1; }
let vv: v.T = 2;
v.foo;
