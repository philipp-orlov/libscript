enum F { None = 0, A = 1 << 0, B = 1 << 1, AB = A | B, All = ~(~0 << 2) }
let f = F.A | F.B;
f.foo;
f = 3;
f = "x";
f |= F.A;
f &= ~F.B;
if (f & F.A) f.foo;
const g: F = F.A | F.B;
const h: F.A = F.A | F.B;
F.All.foo;
function has(x: F, y: F) { return (x & y) === y; } has(1, 9);
has(F.A, "A");
for (const k in F) { F[k]; F[k as keyof typeof F].foo; }
const names = Object.keys(F).filter(k => isNaN(Number(k)));
names.foo;
const v: (typeof F)[keyof typeof F] = 9;
const n: number = F.A;
const s: `${F}` = "5";
F.A + F.B;
const m: { [k in F]?: string } = { [F.A]: 1 };
const mm: Record<F, 1> = {};
switch (f) { case F.A: f.foo; break; case 77: } F.A === F.B;
f === F.B;
let e2: F = F["A"];
F["C"];
