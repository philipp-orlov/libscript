interface P { a: number; b?: string; readonly c: boolean }
type K = keyof P;
const k: K = "d";
type V = P[K];
const v: V = null;
type Bad = P["d"];
type Bad2 = P[number];
type Arr = string[][number];
const x: Arr = 1;
type Tup = [1, "a"][2];
type Tup2 = [1, "a"]["length"];
const y: Tup2 = 3;
type Kn = keyof [1, 2];
const kn: Kn = "foo";
type Ks = keyof { [k: string]: 1 };
const ks: Ks = true;
function f<T, K extends keyof T>(t: T, k: K, v: T[K]) { t[k] = v; t[k] = 1; t["x"]; const s: string = k; }
function g<T extends P>(t: T, k: keyof T) { t.a = 1; t["a"].toFixed(); t[k].foo; t.b.length; }
f({ a: 1 }, "a", "s");
type Deep = { a: { b: { c: 1 } } }["a"]["b"]["d"];
declare const p: P;
declare const kk: K;
p[kk].toFixed();
p[kk] = 1;
