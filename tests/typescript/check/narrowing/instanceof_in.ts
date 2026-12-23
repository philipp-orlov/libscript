class A { a = 1; m() {} } class B extends A { b = 2 } class C { c = 3 }
function f(x: A | C | string) { if (x instanceof A) { x.a; x.c; } else { x.c; if (typeof x !== "string") x.c; } if (x instanceof B) x.b.foo; }
function g(x: unknown) { if (x instanceof Date) x.getTime().foo; if (x instanceof Array) x.push(1).foo; if (x instanceof Function) x(); x.foo; }
function h(x: { a: 1 } | { b: 2; a?: 3 } | { c: 4 }) { if ("b" in x) { x.b; x.c; } else { x.b; } if ("z" in x) { x.z.foo; } }
function i(x: object) { if ("k" in x) { x.k.foo; const s: string = x.k; } x.k; }
function j(x: string | A) { "a" in x; if (x instanceof x) {} x instanceof "s"; 1 instanceof A; ({}) instanceof A; }
function k<T>(x: T) { if (x instanceof A) { x.a; const t: T = x; x.b; } "a" in x; }
interface I { i: 1 } declare const I: { new (): I; [Symbol.hasInstance](v: unknown): v is string };
function l(x: string | number) { if (x instanceof I) x.length; else x.length; }
