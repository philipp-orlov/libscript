// @strict: false
const a = { b: { c: null, d: undefined, e: [], f: [null], g: [undefined, null] }, h: null };
a.x;
a.b.x;
const s: string = a;
const t: string = a.b;
function f() { return { p: { q: null, r: [] }, s: undefined }; }
const u: string = f;
f().x;
class A { m = { a: { b: null, c: [] } }; }
const v: number = new A().m;
