const a = [1, "a", { k: [true] }] as const;
a.foo;
a[2].k[0] = false;
a.push(1);
const b = { x: 1, y: { z: "a" }, f() { return 1; } } as const;
b.x = 2;
b.y.z = "b";
b.foo;
const c = `a${1}` as const; c.foo;
const d = -1 as const; d.foo;
const e = (c ? 1 : 2) as const;
const f = c as const;
function g(x: number[]) { }
g([1, 2] as const);
let h = "x" as const;
h = "y";
const i = [...a, 3] as const; i.foo;
const j = Symbol() as const;
const k = [] as const; k.length = 1;
