// @exactOptionalPropertyTypes: true
interface O { a?: string; b?: number | undefined; c: string }
const x: O = { a: undefined, c: "x" };
const y: O = { b: undefined, c: "x" };
declare let o: O;
o.a = undefined;
o.b = undefined;
delete o.a;
o.a.length;
declare const p: { a?: string | undefined; c: string };
o = p;
const q: Required<O> = { a: "x", b: undefined, c: "x" };
const r: Partial<O> = { c: undefined };
function f(o: { a?: 1 }) { if ("a" in o) { const n: 1 = o.a; } const { a } = o; const m: 1 = a; }
f({ a: undefined });
f({ ...o, a: undefined });
const t: [1?, 2?] = [undefined, 2];
class K { a?: string; m() { this.a = undefined; } }
