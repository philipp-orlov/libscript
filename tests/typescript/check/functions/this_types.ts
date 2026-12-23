interface T { x: number; get(this: T): number; }
const t: T = { x: 1, get() { return this.x + this.y; } };
const g = t.get;
g();
t.get.call({ x: 1 });
function f(this: { n: number }, a: string) { this.n; this.m; }
f("a");
f.call({ n: 1 }, "a");
f.call({ n: "1" }, "a");
f.call({ n: 1 }, 1);
const bound = f.bind({ n: 1 });
bound("x");
bound(1);
f.apply({ n: 1 }, ["a", "b"]);
function noThis() { return this.x; }
const o = { a: 1, m() { return () => this.a.foo; }, p: () => this };
function v(this: void) {}
o.m.call(1);
class K { a = 1; m() { [1].forEach(function () { this.a; }); [1].forEach(() => { this.a; }); } }
const arrow = (this: number) => 1;
function late(a: number, this: string) {}
