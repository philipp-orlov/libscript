declare function f<const T>(x: T): T;
const a = f({ a: 1, b: ["x", "y"] });
a.a = 2;
a.b.push("z");
const b: "y" = a.b[0];
declare function g<const T extends readonly unknown[]>(x: T): T;
const c = g([1, "a", { q: true }]);
c[2].q = false;
c[3];
declare function h<const T extends unknown[]>(x: T): T;
const d = h([1, 2]);
const e: [1, 2] = d;
declare function k<T extends readonly string[]>(x: T): T;
const l: readonly ["a"] = k(["a"]);
class R<const T> { constructor(public t: T) {} }
new R([1]).t.push(2);
type Bad<const T> = T;
interface Bad2<const T> {}
let v = { m: "x" };
f(v).m = "y";
