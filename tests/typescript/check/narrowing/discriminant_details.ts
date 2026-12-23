type A = { k: 1; a: 1 } | { k: 2; b: 2 } | { k: undefined; c: 3 } | { k?: null; d: 4 };
function f(x: A) { if (x.k) x.foo; else x.foo; if (x.k === 1) x.a.foo; if (x.k === undefined) x.foo; if (!x.k) x.foo; switch (x.k) { case 1: x.b; break; case 2: x.b.foo; } }
type B = { err: Error; data?: undefined } | { err?: undefined; data: string };
function g(x: B) { if (x.err) { x.data.foo; return; } x.data.foo; }
function h({ err, data }: B) { if (err) { data.foo; return; } data.foo; }
type C = { t: string; s: 1 } | { t: "a"; n: 2 };
function i(x: C) { if (x.t === "a") x.foo; else x.foo; }
type D = { v: { t: "a" }; p: 1 } | { v: { t: "b" }; q: 2 };
function j(x: D) { if (x.v.t === "a") x.p; }
type E = [0, string] | [1, number];
function k(x: E) { if (x[0] === 0) x[1].foo; else x[1].foo; }
type F = { ok: true; v: 1 } | { ok: false; e: 2 };
function l(x: F) { if (!x.ok) x.v; if (x.ok === true) x.e; const r = x.ok ? x.v.foo : x.e.foo; x.ok && x.v.foo; x.ok || x.e.foo; if ("v" in x) x.e; }
