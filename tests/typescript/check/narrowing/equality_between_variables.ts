function a(x: string | number, y: string | boolean) { if (x === y) { x.foo; y.foo; } else { x.foo; } if (x == y) x.foo; if (x !== y) return; x.length; }
function b(x: 1 | 2 | 3, y: 2 | 3 | 4) { if (x === y) x.foo; if (x === 1) x.foo; else if (x === 2) x.foo; else x.foo; }
function c(x: unknown, y: string) { if (x === y) x.foo; if (x === undefined) x.foo; if (x === "a" || x === 1) x.foo; if (y === x) x.foo; }
function d(x: string | null | undefined) { if (x == null) x.foo; else x.foo; if (x === undefined) return; x.length; if (x !== null) x.foo; }
function e(x: { a: 1 } | "s" | null) { if (x === "s") x.foo; else if (x === null) x.foo; else x.foo; }
function f(x: string, y: "a" | "b") { if (x === y) x.foo; if (x === "a") x.foo; else x.foo; }
function g(x: boolean | "a") { if (x === true) x.foo; else x.foo; if (x === !0) x.foo; }
function h(x: number | bigint) { if (x === 1n) x.foo; }
