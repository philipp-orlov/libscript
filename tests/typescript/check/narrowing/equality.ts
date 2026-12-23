function f(x: string | number, y: number | boolean) { if (x === y) { x.toFixed(); y.toFixed(); } else { x.toFixed(); } }
function g(x: "a" | "b" | "c") { if (x === "a" || x === "b") { const c: "c" = x; } else { const a: "a" = x; } if (x !== "a") x = "a"; const z: "b" = x; }
function h(x: unknown) { if (x === "s") x.length.foo; if (x === null) x.foo; if (x == null) x.foo; else x.foo; }
function i(x: string | null | undefined) { if (x == null) { const u: undefined = x; } if (x != undefined) x.foo; if (x !== undefined) x.length; }
function j(x: { a: 1 } | null, k: { a: 1 } | undefined) { if (x === k) x.a; if (x?.a === 1) x.a; if (x?.a !== 1) x.a; }
function k(x: boolean) { if (x === true) return; const t: true = x; if (x) x.foo; }
enum E { A, B, C }
function l(e: E) { if (e === E.A) return; if (e === E.B) return; const b: E.B = e; if (e === E.A) {} }
function m(x: 1 | 2, y: 2 | 3) { if (x === y) { const o: 1 = x; const t: 3 = y; } switch (x) { case y: x.foo; } }
function n(o: { a: string | null; b: { c?: number } }) { if (o.a !== null && o.b.c !== undefined) { o.a.length; o.b.c.toFixed(); o.b = {}; o.a.length; o.b.c.toFixed(); } }
