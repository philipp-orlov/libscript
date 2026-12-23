function f(a = 1, b = a, c = d, d = 2) { a.foo; }
f("x");
f(undefined, 1);
function g(a: string = 1, b: number | undefined = undefined) { b.foo; }
function h({ a = 1, b }: { a?: number; b: string } = {}) { a.foo; }
h();
h({ b: 1 });
function i({ a, b } = { a: 1, b: "x" }) { a.foo; b.foo; }
i({ a: 1 });
i({ a: "x", b: 1 });
function j(a?: number = 1) { }
function k(a = k2, k2 = 1) { }
const l = (a: number, b = a.foo) => b;
function m([x, y] = [1, "a"]) { x.foo; y.foo; }
m([1]);
