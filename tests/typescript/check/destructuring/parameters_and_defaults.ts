function a({ x, y = 1 }: { x: string; y?: number }) { x.foo; y.foo; }
a({ x: 1 });
a({});
a();
function b({ x = 1, y: { z = "a" } = {} } = {}) { x.foo; z.foo; }
b({ x: "s" });
b({ y: { z: 1 } });
b({ q: 1 });
function c([p, q = 2]: [string, number?]) { p.foo; q.foo; }
c(["x", "y"]);
c([]);
function d({ x }) { x.foo; }
function e([x, ...r]: number[]) { r.foo; x.foo; }
const f = ({ x }: { x: 1 }, [y] = [x]) => y.foo;
f({ x: 2 });
function g({ x, ...rest }: { x: 1; y: 2; z: 3 }) { rest.x; rest.y.foo; }
function h({ x }: { x: string } | { x: number }) { x.foo; }
function i({ a: { b } }: { a?: { b: 1 } }) { b; }
