function f(x: string | number[] | Date) {
  if (x.constructor === Date) x.foo;
  if (x.constructor === Array) x.foo;
}
class S { static [Symbol.hasInstance](x: unknown): x is string { return true; } }
function g(x: unknown) { if (x instanceof S) x.foo; }
class A { a = 1; } class B { b = 1; } class C { a = 1; }
function h(x: A | B) { if (x instanceof A) x.foo; else x.foo; if (x instanceof C) x.foo; else x.foo; }
function i(x: A) { if (x instanceof B) { x.a; x.b; x.foo; } if (x instanceof C) x.foo; else x.foo; }
function j(x: object, K: new () => A, L: abstract new () => B, M: Function, N: {}) { if (x instanceof K) x.foo; if (x instanceof L) x.foo; if (x instanceof M) x.foo; x instanceof N; x instanceof 1; 1 instanceof K; }
