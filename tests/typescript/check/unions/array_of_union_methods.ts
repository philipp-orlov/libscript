declare const a: string[] | number[];
a.map(x => x.foo);
a.filter(x => x.foo);
a.push("x");
a.push(1);
a.indexOf("x");
a.forEach((x: string) => { });
a.find(x => true).foo;
a.concat(["x"]);
a.length.foo;
a[0].foo;
a.slice().foo;
a.reduce((s, x) => s, 0).foo;
declare const b: readonly string[] | [number, number];
b.map(x => x.foo);
b.includes(1);
for (const x of a) x.foo;
const [c, d] = b;
c.foo;
declare const e: { f: (x: string) => 1 } | { f: (x: number, y: 1) => 2 };
e.f("x");
e.f("x" as never, 1).foo;
declare const g: { new(): A } | { new(x: 1): B };
class A { a = 1; }
class B { b = 1; }
new g();
new g(1).foo;
