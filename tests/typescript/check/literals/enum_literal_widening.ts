enum E { A, B }
const a = E.A;
let b = E.A;
b = E.B;
b = 5;
b = "x";
const c: E.B = a;
let d = a;
d = E.B;
const o = { e: E.A };
o.e = E.B;
o.e = 7;
const arr = [E.A];
arr.push(E.B, 9);
let f = E.A as const;
f = E.B;
