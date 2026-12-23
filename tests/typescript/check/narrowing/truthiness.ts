function a(x: string | null | undefined) { if (x) { x.length; } else { x.length; const e: "" | null | undefined = x; } }
function b(x?: { a?: { b: number } }) { if (x?.a) { x.a.b.length; } x && x.a; x.a; x!.a!.b; return x?.a?.b.length; }
function c(x: 0 | 1 | 2) { if (!x) { const z: 1 = x; } else { const z: 0 = x; } }
function d(x: boolean | "a" | "") { return x ? (x as true | "a").foo : x.foo; }
declare let s: string | null;
s && s.length; s || s.length; s ?? s.length; (s && s.length).toFixed();
while (s) { s.length; s = null; s.length; }
const t = s || "d"; t.length;
const n = s?.length ?? "x"; n.foo;
if (!s) throw 1; s.length;
function e(x: number[] | null) { return !!x && x.length > 0 && x[0].foo; }
function f(p: Promise<string>) { if (p) {} if (f) {} }
