enum Num { A, B = 5, C, D = B * 2, E = "x".length, F }
enum Str { A = "a", B = "b", C }
enum Mixed { A = 1, B = "b" }
Num.A.toFixed(); Num[0].length; Num["A"]; Num.Z; Num[Num.A].foo; Str["a"]; Str.A.foo; Str[0];
let n: Num = 5; n = 99; n = Str.A; let s: Str = "a"; s = Str.B;
const k: keyof typeof Num = "Q";
const x: number = Num.A | Num.B; const y: Num = Num.A | Num.B; const z: Num.A = 0; const w: Num.B = 1;
if (Num.A === Num.B) {} if (n === Str.A) {}
Num.A = 2; Num = 1; new Num(); Num(); delete Num.A;
enum Dup { A, A } enum Computed { A = Math.random(), B } enum Neg { A = -1, B, C = ~1, D = 1 / 0, E = 0 / 0 }
enum Ref { A = Num.B, B = A, C = Str.A, D } enum Names { "a-b" = 1, 1 = 2, "2" = 3, NaN = 4 }
const rec: Record<Num, string> = { [Num.A]: "a" };
function f(e: Num) { switch (e) { case Num.A: return 1; case 5: return 2; } }
