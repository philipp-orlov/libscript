class A { a = 1; }
declare const x: unknown;
declare const o: object;
declare const s: string;
"a" in o;
"a" in s;
"a" in x;
1 in o;
true in o;
({}) in o;
Symbol() in o;
o instanceof A;
s instanceof A;
x instanceof A;
o instanceof s;
o instanceof {};
o instanceof (() => { });
if (o instanceof A) o.a.foo;
if ("k" in o) o.k.foo;
const b: string = "a" in o;
const c: number = o instanceof A;
class H { static [Symbol.hasInstance](v: unknown): v is string { return true; } }
if (x instanceof H) x.foo;
class I { static [Symbol.hasInstance](v: number) { return "x"; } }
s instanceof I;
