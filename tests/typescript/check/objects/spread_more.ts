const a = { x: 1, y: "a" }; declare const o: { x?: string; z: number }; declare const u: { p: 1 } | { q: 2 };
const b = { ...a, ...o }; b.foo; b.x.foo;
const c = { x: 1, ...a };
const d = { ...a, x: "s" }; d.x.foo;
const e = { ...u, r: 1 }; e.foo;
const f = { ...null, ...undefined, k: 1 }; f.foo;
const g = { ...1, ..."s", ...true, k: 1 }; g.foo;
declare const m: boolean; const h = { ...(m && { k: 1 }) }; h.foo; h.k.foo;
class K { p = 1; get q() { return 1; } m() { } } const i = { ...new K() }; i.m; i.p.foo; i.q;
const j = { ...[1, 2] }; j.foo; j[0].foo;
function l<T>(t: T, k: T & { a: 1 }) { const v = { ...t, a: 1 }; v.foo; v.a = "s"; const w = { ...t, ...k }; w.foo; }
declare const uk: unknown; const n = { ...uk };
