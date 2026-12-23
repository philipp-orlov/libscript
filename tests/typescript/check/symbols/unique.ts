const a = Symbol(); const b: unique symbol = Symbol("b"); let c = Symbol(); declare const d: unique symbol;
const o = { [a]: 1, [b]: "s", [c]: true }; o[a].foo; o[b].foo; o[c]; o[d]; o[Symbol()];
interface I { [a]: number; [d]?: string }
const i: I = { [a]: "s" };
const i2: I = {};
i[d].foo;
type K = keyof I;
const k: K = b;
const k2: typeof a = b;
const k3: symbol = a;
const k4: unique symbol = a;
class C { static readonly s: unique symbol = Symbol(); static t: unique symbol; readonly u: unique symbol; [a] = 1; static [b]() { return 1; } get [d]() { return "x"; } }
new C()[a].foo;
C[b]().foo;
new C()[d].foo;
C.s.foo;
a.description.length;
a.toString().foo;
a + "x";
`${a}`;
a === b;
a === c;
Symbol.iterator.foo;
Symbol.nope;
Symbol.for("x") === a;
new Symbol();
Symbol(1, 2);
+a;
if (a) {} a.valueOf().foo;
switch (a) { case b: }
function f(s: symbol) { if (s === a) { const t: typeof a = s; const v: typeof b = s; } }
const w = { a };
w.a === a;
let x = a;
x = b;
const y = a;
const z: typeof a = y;
({ [Symbol.toPrimitive](h) { return h; } });
({ [Symbol.hasInstance]: 1 });
const { [a]: v1, [b]: v2 } = o;
v1.foo;
v2.foo;
"x" in o;
a in o;
