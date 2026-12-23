type S = "a" | "b"; enum E { X, Y } type U = { t: 1; a: 1 } | { t: 2; b: 2 };
function a(s: S): number { switch (s) { case "a": return 1; case "b": return 2; } }
function b(s: S): number { switch (s) { case "a": return 1; } }
function c(e: E): string { switch (e) { case E.X: return "x"; case E.Y: return "y"; } }
function d(e: E): string { if (e === E.X) return "x"; else if (e === E.Y) return "y"; }
function f(u: U) { switch (u.t) { case 1: return u.a; case 2: return u.b; default: const n: never = u; return n; } }
function g(u: U) { switch (u.t) { case 1: return u.a; default: const n: never = u; return n; } }
function h(b: boolean): number { switch (b) { case true: return 1; case false: return 0; } }
function i(x: S | undefined): number { switch (x) { case "a": case "b": return 1; } }
const r1: number = a("a") + ((s: S) => { switch (s) { case "a": return 1; case "b": return 2; } })("b");
const r2: number = ((s: S) => { switch (s) { case "a": return 1; } })("b");
