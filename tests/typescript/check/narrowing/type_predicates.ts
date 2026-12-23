function isS(x: unknown): x is string { return typeof x === "string"; }
function f(x: string | number) { if (isS(x)) { x.length; } else { x.length; } }
function assert(x: unknown, m?: string): asserts x { if (!x) throw 1; }
function assertN(x: unknown): asserts x is number { }
function g(x: string | null, y: unknown) { assert(x); x.length; assertN(y); y.toFixed(); y.foo; }
const assertB = (x: unknown): asserts x is boolean => {};
function h(x: unknown) { assertB(x); x.valueOf().foo; }
const assertC: (x: unknown) => asserts x is string = () => {}; function i(x: unknown) { assertC(x); x.length.foo; }
class K { isA(): this is A { return true; } a?: number; assertA(): asserts this is A {} }
class A extends K { b = 1 }
function j(k: K) { if (k.isA()) k.b.foo; k.b; k.assertA(); k.b; }
const isN = (x: string | number) => typeof x === "number";
[1, "a"].filter(isN).map(x => x.length);
[1, null].filter(x => x !== null).map(x => x.foo);
[1, null].filter(Boolean).map(x => x.toFixed());
function bad(x: string): x is number { return true; } function bad2(x: string): asserts x is number {}
const wrong: (x: any) => x is string = (x: any): x is number => true;
