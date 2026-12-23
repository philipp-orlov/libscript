enum A { X, Y } enum B { X, Y } namespace N { export enum A { X, Y } export enum C { X } } enum One { X }
declare let a: A, b: B, na: N.A, o: One;
a = b; a = na; na = a; a = A.X; a = B.X; let n: number = a; a = n; let ax: A.X = a; o = 0; o = 1; o = One.X;
function f(x: A) {} f(0); f(2); f(b); f(A.Y); f("X");
const obj: { e: A } = { e: 1 }; const obj2: { e: A } = { e: 7 }; const arr: A[] = [0, 1, 2];
type Vals = `${A}`;
const v: Vals = "2";
enum S { P = "p", Q = "q" }
type SV = `${S}`;
const sv: SV = "z";
const s1: S = "p" as S;
const s2: S = sv;
const s3: string = S.P;
let u: A | string = B.X;
let i: A & number = 1;
const r: { [k in A]: string } = { 0: "a", 1: 1 };
r[A.X].foo;
r[a].foo;
r[b];
if (a === b) {}
if (a == n) {}
if (a === A.X && a === A.Y) {} a + b;
a + "s";
a++;
a += 1;
a = a | 1;
-a;
S.P + 1;
S.P * 2;
a < b;
a < S.P;
