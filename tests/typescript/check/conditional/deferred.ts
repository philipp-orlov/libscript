type If<C extends boolean, A, B> = C extends true ? A : B;
function f<C extends boolean>(c: C): If<C, string, number> {
  if (c) return "a";
  return 1 as If<C, string, number>;
}
f(true).foo;
f(false).foo;
f(Math.random() > 1).foo;
function g<T>(x: T extends string ? 1 : 2) { x.foo; const a: 1 | 2 = x; const b: 1 = x; }
function h<T extends string>(x: T extends string ? 1 : 2) { const a: 1 = x; }
function i<T, U extends T>(x: T extends string ? 1 : 2, y: U extends string ? 1 : 2) { x = y; }
function j<T>(x: T): T extends string ? "a" : "b" { return "a"; }
function k<T>(x: Exclude<T, null>, y: T) { x = y; y = x; }
function l<T extends { a: 1 } | null>(x: Extract<T, object>) { x.a.foo; x.b; }
