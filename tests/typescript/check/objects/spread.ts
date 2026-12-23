const a = { x: 1, y: "s" };
const b = { ...a, y: 2 };
const n: string = b.y;
const c = { y: 2, ...a };
const d = { x: 1, ...{ x: "a" as string | undefined } };
const e: { x: number } = d;
declare const opt: { x?: string };
const f = { x: 1, ...opt };
const g: { x: number } = f;
const h = { ...null, ...undefined, ...(Math.random() > 0.5 && { q: 1 }) };
h.q.toFixed();
const i = { ...1, ..."s" };
class C { p = 1; m() {} get g() { return 1; } }
const j = { ...new C() };
j.p; j.g; j.m;
function gen<T extends object>(t: T) { const r = { ...t, z: 1 }; r.z; const u: T = r; r.w; return r; }
gen({ k: 1 }).k;
function gen2<T>(t: T) { return { ...t }; }
const k = { ...[1, 2] };
k[0];
