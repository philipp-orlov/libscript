type K = "a" | "b" | "c";
function never(x: never): never { throw x; }
function f(k: K): number { switch (k) { case "a": return 1; case "b": return 2; default: return never(k); } }
function g(k: K): number { switch (k) { case "a": case "b": return k === "a" ? 1 : k === "c" ? 2 : 3; } }
function h(k: K) { switch (true) { case k === "a": const a: "b" = k; break; case k === "b": k.foo; break; default: const c: "a" = k; } }
function i(x: string | number | boolean) { switch (typeof x) { case "string": x.length; case "number": x.length; break; case "foo": break; default: const s: string = x; } }
function j(x: { k: "a"; a: 1 } | { k: "b"; b: 2 }): number { switch (x.k) { case "a": return x.a; case "b": return x.b; } }
function l(k: K) { let r: number; switch (k) { case "a": r = 1; break; case "b": r = 2; } return r; }
function m(k: K) { let r: number; switch (k) { case "a": r = 1; break; case "b": r = 2; break; case "c": r = 3; } return r; }
function n(k: K) { switch (k) { case "a": let z = 1; break; case "b": z; z = 2; } }
