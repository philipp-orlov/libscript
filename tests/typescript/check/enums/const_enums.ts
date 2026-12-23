// @isolatedModules: false
const enum C { A = 1, B = A << 2, D = "s", E = `t${D}` }
C.A.foo; C["B"]; C[1]; const c = C; const { A } = C; C;
const enum Bad { X = Math.random(), Y = 1 / 0, Z = 0 / 0, W = "a" as any }
let v: C = C.A; v = 2; v = 100; v = C.D; type T = typeof C; let t: T; let u: typeof C.A = 2;
declare const enum Amb { P, Q = 3 } Amb.P; Amb.Q === 4; Amb.P === Amb.Q;
enum Reg { X }
const enum Reg { Y = 1 }
const k: keyof typeof C = "Z";
C.D.length;
const lit: 1 = C.A;
const lit2: "s" = C.D;
