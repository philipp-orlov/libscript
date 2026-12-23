type S = { k: "a"; x: 1 } | { k: "b"; y: 2 } | { k: "c"; z: 3 };
function never(x: never): never { throw x; }
function a(s: S): number { switch (s.k) { case "a": return s.x; case "b": return s.y; case "c": return s.z; } }
function b(s: S): number { switch (s.k) { case "a": return s.x; case "b": return s.y; } }
function c(s: S): number { switch (s.k) { case "a": return 1; default: return never(s); } }
function d(s: S) { switch (s.k) { case "a": case "b": s.foo; break; case "d": break; default: s.foo; } s.foo; }
function e(s: S) { switch (true) { case s.k === "a": s.foo; break; case s.k === "b": s.foo; break; default: s.foo; } }
function f(x: 1 | 2 | 3): string { switch (x) { case 1: case 2: return "x"; case 3: } }
function g(x: string | number) { switch (typeof x) { case "string": return x.foo; case "number": return x.foo; default: x.foo; } }
function h(x: 1 | 2) { let r: string; switch (x) { case 1: r = "a"; break; case 2: r = "b"; } return r; }
function i(x: 1 | 2) { let r: string; switch (x) { case 1: r = "a"; } return r; }
function j(x: boolean) { switch (x) { case true: return 1; case false: return 2; } x.foo; }
