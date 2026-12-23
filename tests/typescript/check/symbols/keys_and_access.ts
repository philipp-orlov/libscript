const a = Symbol("a");
const b = Symbol("b");
declare const c: unique symbol;
interface I { [a]: string; [c]?: number; readonly [b]: boolean }
declare const i: I;
i[a].foo;
i[c].foo;
i[b] = true;
i[Symbol()];
i.a;
const x: I = { [a]: 1, [b]: true };
const y: I = { [a]: "x" };
type K = keyof I;
const k: K = a;
const k2: K = "a";
const k3: K = Symbol();
class C { [a] = 1; static [b] = "x"; [c]() { return 1; } }
new C()[a].foo;
C[b].foo;
new C()[c]().foo;
let d = a;
const e: typeof a = d;
const f: typeof a = b;
if (a === b) { }
const { [a]: g, ...rest } = i;
g.foo;
rest[a];
