function assertIsString(v: unknown, m?: string): asserts v is string { if (typeof v !== "string") throw new Error(m); }
function assertDefined<T>(v: T): asserts v is NonNullable<T> {}
class C {
  v?: string;
  assertV(): asserts this is this & { v: string } { if (!this.v) throw 1; }
  static check(x: unknown): asserts x {}
  use() { this.assertV(); this.v.foo; }
}
function f(a: unknown, b: { p?: { q: 1 } | null }, c: C) {
  assertIsString(a);
  a.foo;
  assertDefined(b.p);
  b.p.q.foo;
  c.assertV();
  c.v.foo;
  C.check(typeof b === "string");
  b.foo;
}
const o = { assertIsString }; const local = assertIsString;
function g(a: unknown) { o.assertIsString(a); a.foo; }
function h(a: unknown) { local(a); a.foo; }
function i(x: string): asserts x is number {}
function j(x: string): asserts y {}
const bad = function (x: unknown): asserts x { };
function k(x: string | null) { bad(x); x.length; if (assertDefined(x)) {} }
