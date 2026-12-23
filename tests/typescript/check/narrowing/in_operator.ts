type A = { a: string }; type B = { b: number; c?: 1 }; type C = { c: 2 };
function f(x: A | B | C) {
  if ("a" in x) x.foo; else x.b;
  if ("c" in x) x.foo; else x.foo;
  if (!("b" in x)) x.foo;
  "d" in x ? x.d.foo : x.d;
}
function g(x: unknown) {
  if (typeof x === "object" && x && "k" in x && typeof x.k === "string") { x.k.foo; x.j; }
  if (typeof x === "object" && x !== null && "p" in x && "q" in x) { x.p.foo; x.q.foo; x.r; }
}
class K { #p = 1; static is(x: object): x is K { return #p in x; } f(x: object) { if (#p in x) x.#p.foo; else x.#p; } }
const s = Symbol(); function h(x: { [s]: 1 } | { z: 2 }) { if (s in x) x[s].foo; else x.z.foo; }
